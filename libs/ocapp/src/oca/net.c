/*
 * OpenChime client — network thread. See net.h.
 */

#include "ocs/host.h"
#include "ocs/clock.h"
#include "oca/net.h"
#include "oca/wellknown.h"   /* a published fingerprint, read */
#include "oct/searchq.h"
#include "oca/event.h"
#include "oca/dialmap.h"        /* the harness's addresses */
#include "oca/model.h"        /* oca_model_now_ms: one clock for the backoff deadline */
#include "oca/store.h"
#include "oca/pdm.h"
#include "ocx/hpke.h"   /* ocx_e2e_wipe */
#include "oca/signin.h"
#include "oca/resolve.h"     /* oca_sni_name */

#include "ocw/protocol.h"
#include "ocw/scopes.h"
#include "ocn/tls.h"
#include "ocw/framebuf.h"
#include "ocn/sock.h"       /* POSIX/Winsock shim (also pulls in getaddrinfo) */

#include "ocs/thread.h"
#include "ocs/port.h"
#include "ocs/random.h"
#include "oca/net.priv.h"
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <ctype.h>
#include <string.h>
#include <time.h>

/* Transfers waiting their turn (REQ-140/162). A connection runs one transfer at a
 * time — the daemon's rule — so the rest wait here instead of being refused as
 * busy. It belongs to the net thread and outlives a connection: a job running
 * when the link drops goes back to the front and starts over on the next one. */
typedef struct {
    oca_cmd  **q;
    size_t    n, cap;
    oca_cmd   *active;          /* the job running now, or NULL */
    uint8_t   vstage;          /* POST_VIDEO: 0 poster, 1 video, 3 transcript, 2 ATTACH_MEDIA_SET sent */
    uint64_t  vposter, vvideo, vtranscript; /* POST_VIDEO: the finished uploads */
    uint8_t   ffile;           /* POST_FILES: the file uploading now */
    uint64_t  fids[OCW_MAX_ATTACH]; /* POST_FILES: the finished uploads, in order */
    uint64_t  progress_ms;     /* when the last progress tick went out */
    int       answered;        /* a fetch into memory: its bytes went to the UI thread */
    int       dropped;         /* the page being fetched is no longer wanted: its answer is for nobody */
    int       unsent;          /* a write of the active job's failed: its connection is gone, and it goes again on the next */
    oca_cmd  **sent;           /* posts whose message is written and not answered, in the order they went */
    size_t    n_sent;
} xqueue;

/* Voice-input segments sent and not yet answered (ARCH-112), so an answer can
 * say where it was spoken and in which mode. Net-thread only. The daemon keeps a
 * handful waiting per connection, so a small ring is plenty. */
#define STT_SENT_MAX 16
typedef struct {
    struct { uint32_t id; uint8_t mode; uint64_t channel_id, thread_root; } v[STT_SENT_MAX];
    unsigned next;
} stt_sent;

/* A voice change waiting for my whole profile (oca_client_set_voice): the
 * GET_PROFILE has gone, and the PROFILE_INFO for `me` that answers it is sent
 * back as SET_PROFILE with this voice. Kept across a reconnect, which asks
 * again, so a dropped link does not lose the choice. */
typedef struct { uint64_t me; int on; char voice[96]; } prof_pending;

typedef struct net_step net_step;

struct oca_net {
    ocs_thread   thread;
    prof_pending  pp;
    /* The keyring's refusal has been told this run: told once, not at every
     * reconnect. Net-thread only. */
    int           keyring_refused_told;
    /* How many sends are queued on THIS connection, published by its own net
     * thread for the UI thread to read (obox_publish). One per oca_net: a global
     * made every signed-in workspace report whichever thread published last. */
    atomic_int    obox_pending;
    atomic_int    stop;
    /* Serving a connection, and done saying goodbye on it (out of a call, out
     * of every encrypted DM) once told to quit: oca_net_stop waits for the one
     * while the other holds, so the goodbyes go before the stop. */
    atomic_int    serving, bye_said;
    atomic_int    reconnect_now;   /* set by oca_net_reconnect: cut short the backoff */
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    /* What the thread is waiting for, told to the harness's barrier
     * (oca_net_idle_harness): nothing (it is at work), or the person, or the
     * clock at `rests_until`; and that it has ended. */
    atomic_int       rests;
    _Atomic uint64_t rests_until;
    atomic_int       ended;
    atomic_int       xfers;       /* transfers queued, running, or sent and not answered */
#endif
    char          find[256];       /* the workspace whose server is to be looked up first; "" when it is known */
    oca_net_finder finder;         /* how it is looked up */
    char          host[256];
    int           port;
    char         *token;
    char         *invite;       /* one-shot signup token, else NULL */
    int           invite_reset; /* `invite` is a password reset's token instead */
    char          signin_pref[64];  /* the source to sign in with; "" the first browser one */
    /* A device code (AUTH.md §8.11): this client signs in by a code the person
     * enters on the daemon's page elsewhere. The secret it polls with, kept
     * across a dropped connection, and the interval to poll at. Net thread only. */
    int           device;
    char          device_secret[64];
    unsigned      device_interval;
    uint64_t      device_due;      /* when the next poll is due; 0 when none is waited for */
    /* How the certificate of the last connection that got past it was accepted
     * (cert_judge): whether a trusted authority vouched for it, and which it
     * was. The daemon's pages are opened directly on a CA-trusted daemon and
     * through the loopback tunnel otherwise (AUTH.md §8.10). Written by the net
     * thread, read by the UI thread's oca_net_open_page, under accept_mu. */
    ocs_mutex    accept_mu;
    int           accepted, accepted_ca;
    unsigned char accepted_fp[OCN_TLS_FINGERPRINT_LEN];
    /* A page opened on its own through the tunnel (the password page), and the
     * thread carrying it. */
    oca_loopback  *page_lb;
    ocs_thread   page_th;
    int           page_running;
    atomic_int    page_cancel;
    char          ws_key[288];  /* the workspace as named (oca_workspace_key); "" = host:port */
    int           pin_only;     /* Remember-me off: keep the trusted fingerprint, and nothing else */
    /* The fingerprint the workspace PUBLISHED (ARCH-10, via `.well-known`), used
     * only when nothing is pinned yet -- see oca_net_start_signin. */
    unsigned char published_pin[OCN_TLS_FINGERPRINT_LEN];
    int           have_published_pin;
    /* The certificate last refused as untrusted (net thread), and one the person
     * has since said to trust (set by the UI thread, taken by the net thread). */
    oca_cert_seen  seen;         /* the certificate last put to the person */
    atomic_int    trust_pending;
    unsigned char trust_fp[OCN_TLS_FINGERPRINT_LEN];
    /* A browser sign-in in progress (AUTH.md §8.1): the listener the browser comes
     * back to, the verifier kept for the daemon, and — once the browser has been —
     * the token to present on the next connection. Net thread only, but for
     * `signin_cancel`, which the UI thread sets. */
    oca_loopback  *loopback;
    /* The browser tab that brought the token back, kept waiting until the daemon
     * has accepted or refused it, so its page says which (signin_answer). */
    oca_loopback  *answer_lb;
    char          verifier[OCA_SIGNIN_VERIFIER_LEN + 1];
    char          source_id[64];
    char         *oidc_token;
    /* A direct connection's (AUTH.md §8.5): the provider sends back a code -- held
     * in oidc_token -- and the state the daemon began the sign-in with. */
    char          oidc_state[128];
    atomic_int    signin_cancel;
    char         *store_path;   /* local store for token/pin persistence, or NULL */
    ocp_secret    *secret;       /* borrowed OS keyring for the session token, or NULL */
    char          client_type[32]; /* synced-settings bucket id (default "tui") */
    oca_queue     *to_ui;
    oca_queue     *from_ui;
    xqueue     xq;
    stt_sent   stt;           /* voice-input segments awaiting an answer */
    oca_callsig    calls;         /* the call this device is in, and its keys (ARCH-113) */
    oca_pdm        pdm;           /* its private DMs and their keys (PRIVATE-DM.md) */
    ocn_tls_session resume;       /* the daemon's last ticket: a reconnect resumes (ARCH-22) */
    net_step      *step;         /* a stepped connection (oca_net_seam_start_stepped), or NULL */
};

/* ---- the offline outbox, in memory (REQ-102, ARCH-88) ----------------------
 * A message, reply or poll is recorded here before it goes out and removed on its SEND_ACK, so a
 * drop mid-flight leaves it to be resent on reconnect — deduped by the daemon on
 * the idempotency token. It lives for the life of the process and no longer: the
 * requirement is "queued locally, sent automatically on reconnect", and a client
 * that writes nothing to disk cannot honour more than that. A message still
 * queued when the app exits is lost, which is why a frontend should warn on quit
 * while oca_net_outbox_pending() is non-zero. */
/* What is kept is the command itself, so a resend is the same message: still the
 * same forward (REQ-057), reply or poll. */
/* `owner` is the connection whose sends these are: what obox_publish tells. */
#define OBOX_MAKING 8
typedef struct {
    oca_cmd **v; size_t n, cap; oca_net *owner;   /* SEND, REPLY and POST_POLL, by their `idem` */
    /* Channels asked to be made and not answered yet, in the order asked, which
     * is the order the daemon answers in. */
    char making[OBOX_MAKING][OCW_MAX_CHANNEL_NAME + 1];
    int  n_making;
} obox;

/* The UI thread must not walk the outbox (net-thread-owned), so the net thread
 * publishes just its size on the connection that owns it. A stale-by-one-tick
 * read is fine: this drives a confirm-on-quit prompt, not a correctness decision.
 *
 * It is per-connection because the outbox is. A single global made a client with
 * two workspaces signed in report whichever net thread published last: a
 * workspace with messages queued read zero because the other one had none, so the
 * app could quit without the warning that count exists to raise -- and the two
 * threads writing it was a data race besides. Atomic, because two threads do
 * publish, each to its own. */
static void obox_publish(const obox *o) {
    if (o->owner) atomic_store(&o->owner->obox_pending, (int)o->n);
}
int oca_net_outbox_pending(oca_net *n) { return n ? atomic_load(&n->obox_pending) : 0; }

/* Take `c`: 1, or 0 (still the caller's) when there is no room for it. */
static int obox_add(obox *o, oca_cmd *c) {
    if (o->n == o->cap) {
        size_t want = o->cap ? o->cap * 2 : 16;
        oca_cmd **q = realloc(o->v, want * sizeof *q);
        if (!q) return 0;
        o->v = q; o->cap = want;
    }
    o->v[o->n++] = c;
    obox_publish(o);
    return 1;
}
static oca_cmd *obox_find(const obox *o, const uint8_t idem[OCW_IDEM_SIZE]) {
    for (size_t i = 0; o && i < o->n; i++) if (memcmp(o->v[i]->idem, idem, OCW_IDEM_SIZE) == 0) return o->v[i];
    return NULL;
}
static void obox_remove(obox *o, const uint8_t idem[OCW_IDEM_SIZE]) {
    size_t w = 0;
    for (size_t i = 0; i < o->n; i++) {
        if (memcmp(o->v[i]->idem, idem, OCW_IDEM_SIZE) == 0) { oca_cmd_free(o->v[i]); continue; }
        o->v[w++] = o->v[i];
    }
    o->n = w;
    obox_publish(o);
}
static void obox_free(obox *o) {
    for (size_t i = 0; i < o->n; i++) oca_cmd_free(o->v[i]);
    free(o->v); o->v = NULL; o->n = o->cap = 0;
    obox_publish(o);
}

/* The store-backed connection context (session token + trusted fingerprint persistence),
 * threaded through run_connection so the net thread persists across restarts. */
typedef struct {
    oca_store   *store;                          /* NULL = no persistence */
    oca_store   *pins;        /* where the trusted fingerprint is kept — set even when `store` is not,
                               * because a pin is not what Remember-me is about (ARCH-10) */
    char       *workspace;                       /* the key; rewritten in place if the workspace moves */
    uint8_t     pin[OCN_TLS_FINGERPRINT_LEN];
    int         have_pin;                       /* pin loaded/captured this run */
    int         logged_out;                     /* set on /logout: drop the stored token */
    obox       *obox;                           /* in-memory outbox (REQ-102) */
} conn_store;

/* ---- helpers ---- */

/* Copy a wire slice into a fixed buffer, NUL-terminated and truncated to fit. */
static void slice_to_buf(ocw_slice sl, char *out, size_t cap) {
    size_t n = sl.len < cap - 1 ? sl.len : cap - 1;
    if (n && sl.ptr) memcpy(out, sl.ptr, n);
    out[n] = '\0';
}

/* An error for the frontend: its sentence, what it is about (oca_client_err)
 * and the daemon's code it answers (0 if none). */
/* The longest "Not sent: <reason>" said for a content check's refusal: its
 * reason is at most 200 characters (DLP.md). */
#define OCA_DLP_SAY_MAX 1024

static void push_err_ex(oca_queue *to_ui, oca_client_err kind, uint16_t code, const char *msg) {
    oca_ev *e = oca_ev_new(OCA_EV_ERROR);
    if (e) { e->body = strdup(msg); e->err_kind = (uint8_t)kind; e->err_code = code; oca_queue_push(to_ui, e); }
}

static void push_err(oca_queue *to_ui, const char *msg) { push_err_ex(to_ui, OCA_CERR_OTHER, 0, msg); }

static void push_simple(oca_queue *to_ui, int type, uint64_t user_id) {
    oca_ev *e = oca_ev_new(type);
    if (e) { e->user_id = user_id; oca_queue_push(to_ui, e); }
}

/* What came of the channel asked for first: made, as `cid`; or not, with the
 * daemon's `code`, or 0 when the connection went before it said. */
static void made(obox *o, oca_queue *to_ui, int at, uint64_t cid, uint16_t code) {
    oca_ev *e = oca_ev_new(OCA_EV_CHANNEL_MADE);
    if (e) { e->channel_id = cid; e->err_code = code; e->body = strdup(o->making[at]); oca_queue_push(to_ui, e); }
    memmove(o->making[at], o->making[at + 1], (size_t)(o->n_making - at - 1) * sizeof o->making[0]);
    o->n_making--;
}

static void gen_idem(uint8_t out[OCW_IDEM_SIZE]) {
    /* From the operating system's generator; rand() only if that fails. */
    if (ocs_random_bytes(out, OCW_IDEM_SIZE) == 0) return;
    for (int i = 0; i < (int)OCW_IDEM_SIZE; i++) out[i] = (uint8_t)rand();
}

/* The bytes of a stepped connection (oca_net_seam_start_stepped): what the test fed
 * in and the connection has not read yet, whether the test has closed it, and
 * what the connection wrote and the test has not taken yet. */
typedef struct {
    uint8_t *in;  size_t in_len, in_off, in_cap;   /* in[in_off..in_len) is still to be read */
    int      in_closed;
    int      out_gone;                             /* writes fail; what was fed is still read */
    uint8_t *out; size_t out_len, out_cap;
} net_mem;

static int bytes_append(uint8_t **buf, size_t *len, size_t *cap, const uint8_t *bytes, size_t n) {
    if (*len + n > *cap) {
        size_t want = *cap ? *cap : 4096;
        while (want < *len + n) want *= 2;
        uint8_t *b = realloc(*buf, want);
        if (!b) return -1;
        *buf = b; *cap = want;
    }
    if (n) memcpy(*buf + *len, bytes, n);
    *len += n;
    return 0;
}

/* The next piece of what a stepped connection was fed into `fb`, a read's
 * worth at most, as a socket would give it. 0, or -1 when nothing is left or
 * the buffer would not take it. */
static int mem_read(net_mem *m, ocw_framebuf *fb) {
    if (m->in_off >= m->in_len) { m->in_off = m->in_len = 0; return -1; }
    size_t n = m->in_len - m->in_off < 4096 ? m->in_len - m->in_off : 4096;
    if (ocw_framebuf_push(fb, m->in + m->in_off, n) != 0) return -1;
    m->in_off += n;
    if (m->in_off == m->in_len) m->in_off = m->in_len = 0;
    return 0;
}

/* Where a connection's bytes go and come from: its TLS session on a socket,
 * or, for a stepped connection, `mem`. `cancel`, when
 * set, ends its waits (the probe's). */
typedef struct { ocn_tls_conn *tls; int fd; net_mem *mem; oca_cancel *cancel; } net_link;

static int dial(const char *host, int port) {
    /* Each address a bounded few seconds, in the system's order (sock.h), so a
     * dead IPv6 route does not hold the connection for the kernel's minutes. */
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    ocn_connect_ops ops;
    if (oca_dialmap_addrs_harness(host, &ops)) {
        int afd = ocn_connect_any_ops(host, port, OCN_CONNECT_PER_ADDR_MS, &ops);
        if (afd >= 0) ocn_sock_setnonblock(afd);
        return afd;
    }
    char ip[64];
    if (oca_dialmap_dial_harness(host, &port, ip, sizeof ip)) host = ip;
#endif
    int fd = ocn_connect_any(host, port, OCN_CONNECT_PER_ADDR_MS);
    if (fd >= 0) ocn_sock_setnonblock(fd);
    return fd;
}

static void wait_io(int fd, ocn_tls_status st, int timeout_ms) {
    ocn_poll(fd, st == OCN_TLS_WANT_WRITE, timeout_ms);
}

/* Until `l`'s socket is ready for what TLS asked: the probe's for as long as
 * that takes, or until it is cancelled; a connection's in turns, so a stop is
 * seen. */
static void link_wait(const net_link *l, ocn_tls_status st) {
    if (l->cancel) oca_cancel_wait(l->cancel, l->fd, st == OCN_TLS_WANT_WRITE);
    else wait_io(l->fd, st, 500);
}

/* Drive a TLS handshake to completion. Returns 0 on success, -1 on error. */
static int do_handshake(ocn_tls_conn *c, int fd, atomic_int *stop) {
    for (;;) {
        if (*stop) return -1;
        ocn_tls_status st = ocn_tls_handshake(c);
        if (st == OCN_TLS_OK) return 0;
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) { wait_io(fd, st, 500); continue; }
        return -1;
    }
}

/* Write all bytes, waiting on the socket as needed; a stepped connection keeps
 * them for the test. 0 ok, -1 error. */
static int write_all(net_link *l, const uint8_t *buf, size_t len, atomic_int *stop) {
    if (!l) return -1;
    if (l->mem) return l->mem->out_gone ? -1 : bytes_append(&l->mem->out, &l->mem->out_len, &l->mem->out_cap, buf, len);
    size_t sent = 0;
    while (sent < len) {
        if (*stop || oca_cancelled(l->cancel)) return -1;
        size_t n = 0;
        ocn_tls_status st = ocn_tls_write(l->tls, buf + sent, len - sent, &n);
        if (st == OCN_TLS_OK) { sent += n; continue; }
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) { link_wait(l, st); continue; }
        return -1;
    }
    return 0;
}
/* Write one message of the outbox's, the first time or again: under its own
 * token, so a resend after a reconnect is one message to the daemon (REQ-093). */
static void obox_write(net_link *l, atomic_int *stop, const oca_cmd *c) {
    uint8_t buf[OCW_MAX_FRAME_SIZE]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_slice body = ocw_slice_str(c->body ? c->body : "");
    ocw_result r;
    if (c->type == OCA_CMD_REPLY) {
        ocw_send_reply sr; memset(&sr, 0, sizeof sr);
        sr.channel_id = c->channel_id;
        memcpy(sr.idem, c->idem, sizeof sr.idem);
        sr.parent_id = c->message_id;
        sr.also_channel = c->also_channel;
        sr.body = body;
        r = ocw_encode_send_reply(&w, OCW_PROTOCOL_VERSION, &sr);
    } else if (c->type == OCA_CMD_POST_POLL) {
        /* A poll (REQ-225), answered as a SEND is: the ack, then the
         * message, its action and its poll come back like anyone's. */
        ocw_post_poll pp; memset(&pp, 0, sizeof pp);
        pp.channel_id = c->channel_id;
        memcpy(pp.idem, c->idem, sizeof pp.idem);
        pp.parent_id = c->message_id;
        pp.question = body;
        pp.flags = c->poll_flags;
        pp.close_at_ms = c->poll_close_at_ms;
        pp.n_options = c->n_poll_opts > OCW_POLL_MAX_OPTIONS ? OCW_POLL_MAX_OPTIONS : c->n_poll_opts;
        for (uint8_t i = 0; i < pp.n_options; i++) pp.options[i] = ocw_slice_str(c->poll_opts[i]);
        r = ocw_encode_post_poll(&w, OCW_PROTOCOL_VERSION, &pp);
    } else {
        ocw_send sd; memset(&sd, 0, sizeof sd);   /* n_attach = 0: a plain text message */
        sd.channel_id = c->channel_id ? c->channel_id : 1;
        memcpy(sd.idem, c->idem, sizeof sd.idem);
        sd.body = body;
        /* The forward source (REQ-057), 0/0 for an ordinary message. Only the two
         * ids: the daemon resolves the author and the excerpt, so this client
         * cannot claim someone said something they did not. */
        sd.src_channel = c->src_channel;
        sd.src_message = c->src_message;
        r = ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &sd);
    }
    if (r == OCW_OK) (void)write_all(l, buf, w.len, stop);
}

/* Block until one full frame is read (used only during handshake/auth). A
 * stepped connection reads what the test fed it, and a frame not all there is
 * a connection lost: nothing more will come while this waits. */
static int read_one(net_link *l, ocw_framebuf *fb, ocw_header *hdr,
                    ocw_rbuf *payload, atomic_int *stop) {
    for (;;) {
        if (*stop || oca_cancelled(l->cancel)) return -1;
        const uint8_t *frame; size_t flen;
        int r = ocw_framebuf_next(fb, &frame, &flen);
        if (r == 1) return ocw_parse_frame(frame, flen, hdr, payload) == OCW_OK ? 0 : -1;
        if (r < 0) return -1;
        if (l->mem) {
            if (mem_read(l->mem, fb) != 0) return -1;
            continue;
        }
        uint8_t buf[4096]; size_t n = 0;
        ocn_tls_status st = ocn_tls_read(l->tls, buf, sizeof buf, &n);
        if (st == OCN_TLS_OK) { if (ocw_framebuf_push(fb, buf, n) != 0) return -1; continue; }
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) { link_wait(l, st); continue; }
        return -1;
    }
}

/* ---- attachment transfer (REQ-140/141, ARCH-69) ----
 * One transfer at a time per connection (matching the daemon). An upload streams
 * a local file out as UPLOAD_CHUNKs within the server-advertised window, then
 * links it into a SEND; a download writes DOWNLOAD_CHUNKs to a local file. The
 * state lives on the net thread and is driven by the serve loop (commands) and
 * dispatch (server frames). */
typedef struct {
    int      mode;        /* 0 idle, 1 upload, 2 download, 3 waiting for ATTACH_MEDIA_OK,
                           * 4 a message's speech (ARCH-111): the download shape over
                           * AUDIO_* frames, keyed by message id rather than attachment;
                           * 5 a voice's audition; 6 a video message's playable copy
                           * (ARCH-135): the download shape over EXPORT_* frames, into
                           * the file the person chose; 7 an image's preview (ARCH-137):
                           * the in-memory download shape over PREVIEW_* frames */
    uint64_t id;          /* attachment id (0 for an upload until UPLOAD_READY) */
    FILE    *fp;          /* the local file (source for upload, sink for download) */
    /* An in-memory download: `fp` is NULL and chunks accumulate here
     * instead. Inline image thumbnails must not write a file — a client stores
     * nothing locally (ARCH-88) — and a temp file for rendering would be exactly
     * the cache that decision removed. */
    uint8_t *buf;
    size_t   buf_len, buf_cap;
    size_t   buf_max;     /* in-memory download ceiling: INLINE_MAX, or a video's */
    const uint8_t *src;   /* an in-memory upload (a recording): read here, not from fp */
    uint64_t total;       /* declared/expected byte size */
    uint64_t done;        /* upload: bytes handed to chunks; download: bytes written */
    uint32_t chunk;       /* max data bytes per chunk (from UPLOAD_READY) */
    uint32_t win_chunks;  /* in-flight window, in chunks (from UPLOAD_READY) */
    uint32_t next_seq;    /* next chunk seq to send (upload) / expect (download) */
    uint32_t acked_seq;   /* upload: chunks the server has acked */
    int      ended;       /* upload: UPLOAD_END has been sent */
    uint64_t channel;     /* upload: channel to link the finished attachment into */
    /* What the finished upload is FOR. 0 posts it as a message, which is
     * every ordinary upload; 1 makes it the user's avatar and posts nothing. Without
     * this an avatar arrived in the transcript as a bare image nobody sent. */
    uint8_t  purpose;
    char     ename[OCW_EMOJI_NAME_MAX + 1];   /* purpose 2: the shortcode to claim it as (REQ-072) */
    char     name[128];   /* filename (upload src basename / download dest label) */
    char    *path;        /* mode 6: the file being written, removed if the copy fails */
    uint8_t  rung;        /* mode 7, and the original fetched in its place: the rung
                           * asked for, which OCA_EV_ATTACHMENT_DATA repeats */
    int      pdf;         /* mode 7, a PDF's: told of when there is none, never its original */
    uint32_t page, pages; /* rung 3: which, and of how many */
} xfer_entry;

/* Per-channel high-water the net thread tracks (from every BROADCAST) so a
 * reconnect can BACKFILL_REQUEST from where each channel left off (REQ-101). It
 * persists across reconnects; the model dedups replays by its own high-water. */
typedef struct { uint64_t channel_id, high_water; } hwrow;
typedef struct { hwrow *v; size_t n, cap; } hwtab;

static void hwtab_note(hwtab *t, uint64_t channel_id, uint64_t message_id) {
    for (size_t i = 0; i < t->n; i++)
        if (t->v[i].channel_id == channel_id) {
            if (message_id > t->v[i].high_water) t->v[i].high_water = message_id;
            return;
        }
    if (t->n == t->cap) {
        size_t cap = t->cap ? t->cap * 2 : 16;
        hwrow *nv = realloc(t->v, cap * sizeof *nv);
        if (!nv) return;
        t->v = nv; t->cap = cap;
    }
    t->v[t->n].channel_id = channel_id; t->v[t->n].high_water = message_id; t->n++;
}
static void hwtab_free(hwtab *t) { free(t->v); t->v = NULL; t->n = t->cap = 0; }

/* The last-seen message id for a channel (0 if none) — the backfill cursor. */
static uint64_t hwtab_get(const hwtab *t, uint64_t channel_id) {
    for (size_t i = 0; i < t->n; i++)
        if (t->v[i].channel_id == channel_id) return t->v[i].high_water;
    return 0;
}

typedef struct {
    oca_queue    *to_ui;
    net_link     *link;       /* where the connection writes (NULL: nowhere) */
    atomic_int *stop;
    xfer_entry     *xfer;
    hwtab    *hw;
    oca_store    *store;      /* token/pin persistence (NULL = none) */
    obox        *obox;       /* in-memory outbox, cleared on each SEND_ACK */
    const char  *workspace;
    const char  *client_type; /* which settings bucket this frontend syncs */
    uint16_t     version;     /* negotiated at WELCOME; every frame must carry it */
    xqueue   *xq;
    stt_sent *stt;
    oca_callsig  *calls;
    const char  *host;        /* where the relay is, for a call (CALLS.md §4) */
    char        *rekey;       /* the stored key, rewritten when the workspace moves (288 bytes) */
    char        *sni;         /* the name the next connection sends (oca_net.ws_key, 288 bytes) */
    /* A live message waiting for its action (REQ-058, ARCH-115). The daemon
     * follows every live message frame with exactly one ACTION, so the frame,
     * its attachments and its forward are held here until that ACTION arrives
     * and then handed on as one: nothing downstream ever sees the message
     * without the answer. Anything unrelated releases the hold unpaired --
     * a replay's messages, whose actions come later on their own. */
    oca_queue    *held;
    uint64_t     held_id;
    int          holding;
    oca_pdm      *pdm;         /* private DMs (PRIVATE-DM.md) */
    prof_pending *pp;         /* a voice change waiting for my profile (NULL: none here) */
} disp_ctx;

/* Hand on whatever is held, in the order it arrived. */
static void held_release(disp_ctx *ctx, oca_queue *to_ui) {
    if (!ctx->held) return;
    void *e;
    while ((e = oca_queue_try_pop(ctx->held)) != NULL) oca_queue_push(to_ui, e);
    ctx->holding = 0;
    ctx->held_id = 0;
}

/* Where a message-bearing frame's events go: held, keyed by its message, when
 * there is somewhere to hold them. */
static oca_queue *held_begin(disp_ctx *ctx, oca_queue *to_ui, uint64_t message_id) {
    if (!ctx->held) return to_ui;
    held_release(ctx, to_ui);
    ctx->holding = 1;
    ctx->held_id = message_id;
    return ctx->held;
}

/* Fill an event's action fields from an ACTION frame. */
static void ev_set_action(oca_ev *e, const ocw_action *ac) {
    e->action_known = 1;
    e->action       = ac->text_len > 0;
    e->action_start = ac->text_start;
    e->action_len   = ac->text_len;
    size_t n = ac->actor_name.len < sizeof e->actor_name - 1 ? ac->actor_name.len : sizeof e->actor_name - 1;
    if (n) memcpy(e->actor_name, ac->actor_name.ptr, n);
    e->actor_name[n] = '\0';
}

static int dispatch(ocw_framebuf *fb, oca_queue *to_ui, disp_ctx *ctx);

struct oca_net_frames { ocw_framebuf fb; oca_queue held; disp_ctx ctx; };

oca_net_frames *oca_net_frames_new(oca_queue *to_ui) {
    oca_net_frames *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    ocw_framebuf_init(&f->fb);
    oca_queue_init(&f->held);
    f->ctx.to_ui   = to_ui;
    f->ctx.link    = NULL;
    f->ctx.version = OCW_PROTOCOL_VERSION;
    f->ctx.held    = &f->held;
    return f;
}

int oca_net_frames_push(oca_net_frames *f, const uint8_t *bytes, size_t len) {
    if (!f || ocw_framebuf_push(&f->fb, bytes, len) != 0) return -1;
    return dispatch(&f->fb, f->ctx.to_ui, &f->ctx);
}

void oca_net_frames_free(oca_net_frames *f) {
    if (!f) return;
    held_release(&f->ctx, f->ctx.to_ui);
    oca_queue_destroy(&f->held);
    ocw_framebuf_free(&f->fb);
    free(f);
}

/* The call engine queued media for the connection: end this thread's wait. */
static void net_wake(void *w) { ocn_wake_signal((ocn_wake *)w); }

/* How the call module writes a frame: on this connection, like everything else. */
static int ctx_write(void *wctx, const uint8_t *buf, size_t len) {
    disp_ctx *ctx = wctx;
    return write_all(ctx->link, buf, len, ctx->stop);
}

/* A write of the running transfer's. One that fails is the connection's end, not
 * the transfer's: whatever the caller then says or resets, the job stays the
 * active one and starts over on the next connection (xq_requeue). */
static int xfer_write(disp_ctx *ctx, const uint8_t *buf, size_t len) {
    if (write_all(ctx->link, buf, len, ctx->stop) == 0) return 0;
    if (ctx->xq) ctx->xq->unsent = 1;
    return -1;
}

static const char *path_basename(const char *path);

/* Push a transfer notice (phase: 0 progress, 1 done, 2 error) to the UI. */
static void xfer_notice(disp_ctx *ctx, uint8_t phase, const char *msg) {
    if (phase && ctx->xq && ctx->xq->unsent) return;   /* neither done nor failed: it goes again */
    oca_ev *e = oca_ev_new(OCA_EV_XFER);
    if (!e) return;
    e->op = phase;
    e->body = msg ? strdup(msg) : NULL;
    if (ctx->xq && ctx->xq->active) {
        e->xfer_tag = ctx->xq->active->xfer_tag;
        if (ctx->xq->active->type == OCA_CMD_POST_FILES) e->xfer_file = ctx->xq->ffile;
    }
    /* An upload counts what the server has acknowledged, which it does once a
     * chunk is written (ARCH-69), not what has merely left for it: a window of
     * chunks in flight would otherwise read as progress nobody has made. */
    xfer_entry *x = ctx->xfer;
    uint64_t done = x->done;
    if (x->mode == 1) {
        uint64_t acked = (uint64_t)x->acked_seq * x->chunk;
        done = phase == 1 ? x->total : acked < x->total ? acked : x->total;
    }
    e->xfer_done = done;
    e->xfer_total = x->total;
    oca_queue_push(ctx->to_ui, e);
}

/* A post's outcome, or (phase 0) that its message is written: nothing moves now, and its answer is waited for. */
static void post_notice(disp_ctx *ctx, const oca_cmd *c, uint8_t phase, uint8_t file, const char *msg) {
    oca_ev *e = oca_ev_new(OCA_EV_XFER);
    if (!e) return;
    e->op = phase;
    e->body = msg ? strdup(msg) : NULL;
    e->xfer_tag = c->xfer_tag;
    e->xfer_file = file;
    e->xfer_done = e->xfer_total = c->sent_size;
    oca_queue_push(ctx->to_ui, e);
}

/* The running post's message is written. It is sent once the daemon says so (REQ-094), and goes again on the next
 * connection if this one ends first (xq_requeue); the next transfer need not wait for that. */
static void post_written(disp_ctx *ctx, uint64_t attach, uint64_t size) {
    xqueue *q = ctx->xq;
    oca_cmd *c = q->active;
    c->sent_file = c->type == OCA_CMD_POST_FILES ? q->ffile : 0;
    c->sent_size = size;
    c->sent_attach = attach;
    q->active = NULL;
    q->sent[q->n_sent++] = c;          /* room was made as it was queued (xq_add) */
    post_notice(ctx, c, 0, c->type == OCA_CMD_POST_FILES ? c->n_paths : 1, NULL);
}

/* The post whose message `idem` names, taken off those waiting for an answer; NULL if none is. The caller frees it. */
static oca_cmd *post_take(xqueue *q, const uint8_t *idem) {
    for (size_t i = 0; q && i < q->n_sent; i++) {
        oca_cmd *c = q->sent[i];
        if (memcmp(c->idem, idem, OCW_IDEM_SIZE) != 0) continue;
        memmove(q->sent + i, q->sent + i + 1, (--q->n_sent - i) * sizeof *q->sent);
        return c;
    }
    return NULL;
}

/* Whether `code`, whose context named `about`, refuses the running upload for a reason no other request shares with it
 * by name: one not begun is refused naming 0, as a channel not made is, for what its conversation will not take; one
 * begun by its id, when the daemon could not go on with it. */
static int upload_refused(const xfer_entry *x, uint16_t code, uint64_t about, int making) {
    if (x->mode != 1 || about != x->id) return 0;
    if (code == OCW_ERR_INTERNAL) return x->id || !making;
    return !x->id && (code == OCW_ERR_UNKNOWN_CHANNEL || code == OCW_ERR_NOT_A_MEMBER || code == OCW_ERR_CHANNEL_ARCHIVED ||
                      code == OCW_ERR_WORKSPACE_SENDER || code == OCW_ERR_FORBIDDEN || code == OCW_ERR_MEDIA_INVALID ||
                      code == OCW_ERR_DEMO_LIMIT);
}

/* The daemon has the message: the post is done. */
static void post_done(disp_ctx *ctx, const oca_cmd *c) {
    char msg[200];
    if (c->type == OCA_CMD_POST_FILES) {
        snprintf(msg, sizeof msg, "posted %u file%s", (unsigned)c->n_paths, c->n_paths == 1 ? "" : "s");
    } else if (c->type == OCA_CMD_UPLOAD) {
        snprintf(msg, sizeof msg, "uploaded %.120s (%llu bytes)", path_basename(c->body), (unsigned long long)c->sent_size);
    } else {
        snprintf(msg, sizeof msg, "%s", c->type == OCA_CMD_POST_SNIPPET ? "snippet posted"
                                      : c->type == OCA_CMD_POST_AUDIO_CLIP ? "audio clip sent" : "video message sent");
        oca_ev *e = oca_ev_new(OCA_EV_MEDIA_POSTED);
        if (e) {
            e->xfer_tag = c->xfer_tag;
            e->attach_id = c->sent_attach;
            e->channel_id = c->channel_id;
            e->parent_id = c->message_id;
            oca_queue_push(ctx->to_ui, e);
        }
    }
    post_notice(ctx, c, 1, c->sent_file, msg);
}

/* A bare progress tick, at most ten a second: enough for a bar or a ring to move
 * smoothly, few enough that a fast link does not flood the UI queue. */
static void xfer_progress(disp_ctx *ctx) {
    uint64_t now = oca_model_now_ms();
    if (ctx->xq && now - ctx->xq->progress_ms < 100 && ctx->xfer->done < ctx->xfer->total) return;
    if (ctx->xq) ctx->xq->progress_ms = now;
    xfer_notice(ctx, 0, NULL);
}

/* Tear down the active transfer (closing the file), leaving it idle. */
/* Cap on an in-memory download. Big enough for any screenshot someone
 * pastes into chat, small enough that a hostile size cannot be used to grow the
 * client without bound. Anything larger falls back to "download to a file". */
#define INLINE_MAX (8u * 1024u * 1024u)

/* The last path component, splitting on EITHER separator. Splitting only on '/'
 * meant a Windows upload declared its whole path as the filename. */
static const char *path_basename(const char *path) {
    const char *b = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\') b = p + 1;
    return b;
}

/* The content type, from the extension. Every upload used to be declared
 * application/octet-stream, so nothing downstream could tell an image from a
 * zip — which makes inline rendering (REQ-142) impossible however good the
 * client is. The server stores what we declare, so it has to be right here. */
static const char *mime_for(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot) return "application/octet-stream";
    static const struct { const char *ext, *mime; } T[] = {
        { "png", "image/png" },   { "jpg", "image/jpeg" }, { "jpeg", "image/jpeg" },
        { "gif", "image/gif" },   { "bmp", "image/bmp" },  { "webp", "image/webp" },
        { "svg", "image/svg+xml" },
        { "pdf", "application/pdf" },
        { "txt", "text/plain" },  { "md",  "text/markdown" }, { "csv", "text/csv" },
        { "log", "text/plain" },
        { "json", "application/json" }, { "xml", "application/xml" },
        { "zip", "application/zip" },   { "gz",  "application/gzip" },
        { "mp4", "video/mp4" },   { "webm", "video/webm" },
        { "mp3", "audio/mpeg" },  { "wav",  "audio/wav" },  { "ogg", "audio/ogg" },
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        const char *e = dot + 1;
        const char *t = T[i].ext;
        size_t k = 0;
        while (t[k] && e[k] && tolower((unsigned char)e[k]) == t[k]) k++;
        if (!t[k] && !e[k]) return T[i].mime;
    }
    return "application/octet-stream";
}

static void xfer_reset(xfer_entry *x) {
    if (x->fp) fclose(x->fp);
    /* A copy that did not arrive whole leaves no file (mode 6 clears `path`
     * once it has). */
    if (x->path) { remove(x->path); free(x->path); }
    free(x->buf);
    memset(x, 0, sizeof *x);
}

/* Emit OCA_EV_ATTACHMENT events for a message's attachment list (BROADCAST /
 * THREAD_REPLY), each folded onto its message by the model. */
/* A wire string as a heap C string (never NULL on success). */
static char *slice_text(ocw_slice s) {
    char *t = malloc(s.len + 1);
    if (!t) return NULL;
    if (s.len) memcpy(t, s.ptr, s.len);
    t[s.len] = '\0';
    return t;
}

/* A wire string into a fixed field, cut to fit and always terminated. */
static void slice_into(char *out, size_t cap, ocw_slice s) {
    size_t n = s.len < cap - 1 ? s.len : cap - 1;
    if (n) memcpy(out, s.ptr, n);
    out[n] = '\0';
}

static void push_attachments_as(oca_queue *to_ui, uint64_t channel_id, uint64_t message_id,
                                const ocw_attach_entry *att, uint16_t n, int type, uint64_t replaced) {
    for (uint16_t i = 0; i < n && i < OCW_MAX_ATTACH; i++) {
        oca_ev *e = oca_ev_new(type);
        if (!e) continue;
        e->attach_id = replaced;
        e->edited_at = att[i].edited_at_ms;
        e->channel_id = channel_id;
        e->message_id = message_id;
        e->parent_id  = att[i].id;        /* attachment id (used to download) */
        e->server_time = att[i].size;
        e->status = att[i].reclaimed;   /* bytes gone; row is a tombstone */
        e->media_kind  = att[i].media_kind;
        e->duration_ms = att[i].duration_ms;
        e->media_w     = att[i].width;
        e->media_h     = att[i].height;
        e->poster_id   = att[i].poster_id;
        e->transcript_id = att[i].transcript_id;
        size_t fn = att[i].filename.len < sizeof e->author_name - 1 ? att[i].filename.len : 0;
        /* filename in body (heap, may be long), mime in author_name (bounded). */
        e->body = malloc(att[i].filename.len + 1);
        if (e->body) { memcpy(e->body, att[i].filename.ptr, att[i].filename.len); e->body[att[i].filename.len] = '\0'; }
        size_t mn = att[i].mime.len < sizeof e->author_name - 1 ? att[i].mime.len : sizeof e->author_name - 1;
        memcpy(e->author_name, att[i].mime.ptr, mn); e->author_name[mn] = '\0';
        (void)fn;
        if (ocw_mime_is_image(att[i].mime) && att[i].alt.len) {   /* an image's description, in the spare slot */
            e->topic = malloc(att[i].alt.len + 1);
            if (e->topic) { memcpy(e->topic, att[i].alt.ptr, att[i].alt.len); e->topic[att[i].alt.len] = '\0'; }
        }
        if (att[i].media_kind == OCW_MEDIA_SNIPPET) {   /* REQ-226 */
            e->topic = malloc(att[i].title.len + 1);
            if (e->topic) { if (att[i].title.len) memcpy(e->topic, att[i].title.ptr, att[i].title.len);
                            e->topic[att[i].title.len] = '\0'; }
            size_t ln = att[i].language.len < sizeof e->emoji - 1 ? att[i].language.len : sizeof e->emoji - 1;
            memcpy(e->emoji, att[i].language.ptr, ln); e->emoji[ln] = '\0';
        }
        oca_queue_push(to_ui, e);
    }
}

static void push_attachments(oca_queue *to_ui, uint64_t channel_id, uint64_t message_id,
                             const ocw_attach_entry *att, uint16_t n) {
    push_attachments_as(to_ui, channel_id, message_id, att, n, OCA_EV_ATTACHMENT, 0);
}

/* Send as many UPLOAD_CHUNKs as the window allows, then UPLOAD_END once the whole
 * file has been streamed. Called on UPLOAD_READY and each UPLOAD_ACK. */
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* An upload stopped by the driver once this much of it is sent, until let go
 * (oca_net_upload_hold_harness): what a drop, a cancel or a refusal midway
 * meets is then always the same. */
static _Atomic uint64_t g_upload_hold = UINT64_MAX;
void oca_net_upload_hold_harness(uint64_t bytes) { atomic_store(&g_upload_hold, bytes); }
static int upload_held(const xfer_entry *x) { return x->mode == 1 && x->id && !x->ended && x->done >= atomic_load(&g_upload_hold); }
#else
static int upload_held(const xfer_entry *x) { (void)x; return 0; }
#endif

static void upload_pump(disp_ctx *ctx) {
    xfer_entry *x = ctx->xfer;
    if (x->mode != 1 || x->id == 0 || x->ended) return;
    static uint8_t frame[OCW_MAX_FRAME_SIZE];
    uint8_t data[OCW_ATTACH_CHUNK_SIZE];
    while (x->done < x->total && (x->next_seq - x->acked_seq) < x->win_chunks && !upload_held(x)) {
        size_t want = (x->total - x->done) < x->chunk ? (size_t)(x->total - x->done) : x->chunk;
        size_t got = want;
        if (x->src) memcpy(data, x->src + x->done, want);
        else got = fread(data, 1, want, x->fp);
        if (got != want) { xfer_notice(ctx, 2, "upload: read error"); xfer_reset(x); return; }
        ocw_upload_chunk uc = { x->id, x->next_seq, { data, got } };
        ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
        if (ocw_encode_upload_chunk(&w, OCW_PROTOCOL_VERSION, &uc) != OCW_OK ||
            xfer_write(ctx, frame, w.len) != 0) {
            xfer_notice(ctx, 2, "upload: send failed"); xfer_reset(x); return;
        }
        x->next_seq++; x->done += got;
    }
    if (x->done) xfer_progress(ctx);
    if (x->done == x->total && !x->ended && !upload_held(x)) {
        ocw_upload_end ue = { x->id };
        ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
        if (ocw_encode_upload_end(&w, OCW_PROTOCOL_VERSION, &ue) == OCW_OK)
            (void)xfer_write(ctx, frame, w.len);
        x->ended = 1;
    }
}

/* Declare an upload, from a file (`fp`) or from memory (`src`). On failure the
 * transfer is left idle with an error notice. */
static void begin_upload(disp_ctx *ctx, uint64_t channel, const char *name, const char *mime,
                         const uint8_t *src, uint64_t total, uint8_t purpose, const char *alt) {
    xfer_entry *x = ctx->xfer;
    FILE *fp = x->fp;                      /* a file upload opened it already */
    memset(x, 0, sizeof *x);
    x->mode = 1; x->fp = fp; x->src = src; x->total = total;
    x->chunk = OCW_ATTACH_CHUNK_SIZE; x->win_chunks = 8;
    x->channel = channel;
    x->purpose = purpose;
    snprintf(x->name, sizeof x->name, "%s", name);
    uint8_t buf[512 + OCW_ALT_TEXT_MAX]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_upload_begin ub; memset(&ub, 0, sizeof ub);
    ub.channel_id = channel;
    gen_idem(ub.idem);
    ub.filename = ocw_slice_str(x->name);
    ub.mime = ocw_slice_str(mime);
    ub.total_size = total;
    ub.media_kind = purpose == 5 ? OCW_MEDIA_SNIPPET : 0;   /* a snippet says so, and is held to its cap */
    ub.alt = ocw_slice_str(alt && ocw_mime_is_image(ocw_slice_str(mime)) ? alt : "");   /* an image's description */
    if (ocw_encode_upload_begin(&w, OCW_PROTOCOL_VERSION, &ub) == OCW_OK &&
        xfer_write(ctx, buf, w.len) == 0) {
        char msg[200]; snprintf(msg, sizeof msg, "uploading %s…", x->name);
        xfer_notice(ctx, 0, msg);
    } else {
        xfer_notice(ctx, 2, "upload: begin failed");
        xfer_reset(x);
    }
}

static void begin_download(disp_ctx *ctx, uint64_t aid, FILE *fp, size_t buf_max, const char *label) {
    xfer_entry *x = ctx->xfer;
    memset(x, 0, sizeof *x);
    x->mode = 2; x->fp = fp; x->id = aid; x->buf_max = buf_max;
    if (label) snprintf(x->name, sizeof x->name, "%s", label);
    uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_download_begin db = { aid };
    if (ocw_encode_download_begin(&w, OCW_PROTOCOL_VERSION, &db) == OCW_OK &&
        xfer_write(ctx, buf, w.len) == 0) {
        if (label) { char msg[200]; snprintf(msg, sizeof msg, "downloading to %s…", x->name); xfer_notice(ctx, 0, msg); }
    } else {
        if (label) xfer_notice(ctx, 2, "download: begin failed");
        xfer_reset(x);
    }
}

/* The playable copy of a video message (ARCH-135), into `fp` at `path`. */
static void begin_export(disp_ctx *ctx, uint64_t aid, FILE *fp, const char *path) {
    xfer_entry *x = ctx->xfer;
    memset(x, 0, sizeof *x);
    x->mode = 6; x->fp = fp; x->id = aid;
    x->path = strdup(path);
    const char *slash = strrchr(path, '/');
    const char *bslash = strrchr(path, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
    snprintf(x->name, sizeof x->name, "%s", slash ? slash + 1 : path);
    uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_export_get eg = { aid };
    if (ocw_encode_export_get(&w, OCW_PROTOCOL_VERSION, &eg) == OCW_OK &&
        xfer_write(ctx, buf, w.len) == 0) {
        char msg[200]; snprintf(msg, sizeof msg, "making a compatible copy for %s…", x->name);
        xfer_notice(ctx, 0, msg);
    } else {
        xfer_notice(ctx, 2, "export: request failed");
        xfer_reset(x);
    }
}

/* An image's preview at `rung` (ARCH-137), into memory. */
static void begin_preview(disp_ctx *ctx, uint64_t aid, uint8_t rung) {
    xfer_entry *x = ctx->xfer;
    memset(x, 0, sizeof *x);
    x->mode = 7; x->id = aid; x->rung = rung; x->buf_max = INLINE_MAX;
    uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_preview_begin pb = { aid, rung };
    if (ocw_encode_preview_begin(&w, OCW_PROTOCOL_VERSION, &pb) != OCW_OK ||
        xfer_write(ctx, buf, w.len) != 0)
        xfer_reset(x);
}

/* Page `page` of a PDF, into memory. */
static void begin_page(disp_ctx *ctx, uint64_t aid, uint32_t page) {
    xfer_entry *x = ctx->xfer;
    memset(x, 0, sizeof *x);
    x->mode = 7; x->id = aid; x->rung = OCW_PREVIEW_RUNG_PAGE_WIRE; x->pdf = 1; x->page = page; x->buf_max = INLINE_MAX;
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_preview_page pp = { aid, page };
    if (ocw_encode_preview_page(&w, OCW_PROTOCOL_VERSION, &pp) != OCW_OK ||
        xfer_write(ctx, buf, w.len) != 0)
        xfer_reset(x);
}

/* No preview at that rung: the original, into memory, in its place -- as
 * oca_client_fetch_attachment would, but answered with the rung asked for. */
static void preview_fall_back(disp_ctx *ctx) {
    xfer_entry *x = ctx->xfer;
    uint64_t aid = x->id;
    uint8_t rung = x->rung;
    xfer_reset(x);
    begin_download(ctx, aid, NULL, INLINE_MAX, NULL);
    if (x->mode == 2) x->rung = rung;
}

/* Bytes of an in-memory transfer, bounded by its ceiling. 0, or -1 when they
 * would pass it or memory ran out. */
static int mem_append(xfer_entry *x, const uint8_t *d, size_t n) {
    if (x->buf_len + n > (x->buf_max ? x->buf_max : INLINE_MAX)) return -1;
    if (x->buf_len + n > x->buf_cap) {
        size_t want = x->buf_cap ? x->buf_cap * 2 : 65536;
        while (want < x->buf_len + n) want *= 2;
        uint8_t *g = realloc(x->buf, want);
        if (!g) return -1;
        x->buf = g; x->buf_cap = want;
    }
    memcpy(x->buf + x->buf_len, d, n);
    x->buf_len += n;
    return 0;
}

/* An in-memory transfer arrived whole: its bytes to the UI thread, which owns
 * them from here. No notice: an image on screen is not something the person
 * asked to be told about. */
static void mem_deliver(disp_ctx *ctx) {
    xfer_entry *x = ctx->xfer;
    int short_read = (x->total && x->done != x->total);
    if (!short_read && x->buf_len) {
        oca_ev *e = oca_ev_new(OCA_EV_ATTACHMENT_DATA);
        if (e) {
            e->message_id = x->id;
            e->count = (uint32_t)x->buf_len;
            e->body = (char *)x->buf;
            e->op = x->rung;
            e->parent_id = x->page;
            e->size = x->pages;
            x->buf = NULL; x->buf_len = x->buf_cap = 0;
            oca_queue_push(ctx->to_ui, e);
            ctx->xq->answered = 1;
        }
    }
    xfer_reset(x);
}

/* A wire string as a heap C string ("" if empty, NULL on failure). */
/* Record a segment as sent, and look up where one was spoken. */
static void stt_note(stt_sent *t, uint32_t id, uint8_t mode, uint64_t channel_id, uint64_t root) {
    unsigned i = t->next++ % STT_SENT_MAX;
    t->v[i].id = id;
    t->v[i].mode = mode;
    t->v[i].channel_id = channel_id;
    t->v[i].thread_root = root;
}

static void stt_where(disp_ctx *ctx, uint32_t id, oca_ev *e) {
    if (!ctx || !ctx->stt) return;
    for (unsigned i = 0; i < STT_SENT_MAX; i++) {
        if (ctx->stt->v[i].id != id) continue;
        e->op = ctx->stt->v[i].mode;
        e->channel_id = ctx->stt->v[i].channel_id;
        e->parent_id = ctx->stt->v[i].thread_root;
        return;
    }
}

/* Send one whole segment: STT_BEGIN, the samples in frames that stay under the
 * size limit, STT_END. Written straight out, not queued behind a transfer: the
 * speaker is waiting on it. Returns 0 or -1 if the connection failed. */
static int send_stt_segment(net_link *conn, atomic_int *stop, stt_sent *t, const oca_cmd *c) {
    static uint8_t buf[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w;
    uint32_t id = (uint32_t)c->xfer_tag;
    ocw_stt_begin sb = { id, c->op, c->channel_id, c->message_id, {0}, (uint32_t)(c->blob_len / 2) };
    gen_idem(sb.idem);
    ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_stt_begin(&w, OCW_PROTOCOL_VERSION, &sb) != OCW_OK) return 0;
    if (write_all(conn, buf, w.len, stop) != 0) return -1;
    stt_note(t, id, c->op, c->channel_id, c->message_id);
    const size_t per = 60000;               /* even, and well inside a frame */
    uint32_t seq = 0;
    for (size_t off = 0; off < c->blob_len; off += per) {
        size_t n = c->blob_len - off < per ? c->blob_len - off : per;
        ocw_stt_chunk ch = { id, seq++, { c->blob + off, n } };
        ocw_wbuf_init(&w, buf, sizeof buf);
        if (ocw_encode_stt_chunk(&w, OCW_PROTOCOL_VERSION, &ch) != OCW_OK) return 0;
        if (write_all(conn, buf, w.len, stop) != 0) return -1;
    }
    ocw_stt_end se = { id };
    ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_stt_end(&w, OCW_PROTOCOL_VERSION, &se) != OCW_OK) return 0;
    return write_all(conn, buf, w.len, stop);
}

static char *slice_dup(ocw_slice s) {
    char *out = malloc(s.len + 1);
    if (!out) return NULL;
    if (s.len) memcpy(out, s.ptr, s.len);
    out[s.len] = '\0';
    return out;
}

/* Ask for one message's speech (ARCH-111). Like a download into memory, but the
 * daemon may have to render it first, so the first frame can be a while coming. */
static void begin_listen(disp_ctx *ctx, uint64_t message_id) {
    xfer_entry *x = ctx->xfer;
    memset(x, 0, sizeof *x);
    x->mode = 4; x->id = message_id; x->buf_max = (size_t)OCW_MAX_ATTACHMENT_SIZE;
    uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_audio_get ag = { message_id };
    if (ocw_encode_audio_get(&w, OCW_PROTOCOL_VERSION, &ag) != OCW_OK ||
        xfer_write(ctx, buf, w.len) != 0) {
        oca_ev *e = ctx->xq->unsent ? NULL : oca_ev_new(OCA_EV_LISTEN_SKIP);
        if (e) { e->message_id = message_id; oca_queue_push(ctx->to_ui, e); }
        xfer_reset(x);
    }
}

/* Ask to hear a voice say the audition sentence (REQ-292). The same download as a
 * message's speech, answered as message 0; a failure is simply no sample, since
 * the choice it would have helped with is still there to make. */
static void begin_voice_preview(disp_ctx *ctx, const char *voice_id, uint64_t user_id) {
    xfer_entry *x = ctx->xfer;
    memset(x, 0, sizeof *x);
    x->mode = 5; x->id = 0; x->buf_max = (size_t)OCW_MAX_ATTACHMENT_SIZE;
    uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    /* With a person, their name as they say it is pronounced (REQ-240). */
    ocw_voice_preview_get vp = { ocw_slice_str(voice_id ? voice_id : ""), user_id };
    if (ocw_encode_voice_preview_get(&w, OCW_PROTOCOL_VERSION, &vp) != OCW_OK ||
        xfer_write(ctx, buf, w.len) != 0)
        xfer_reset(x);
}

/* Open a local file to upload and measure it. On failure the notice has gone
 * and NULL comes back. */
static FILE *open_upload(disp_ctx *ctx, const char *path, uint64_t *size) {
    FILE *fp = fopen(path, "rb");
    if (!fp) { xfer_notice(ctx, 2, "upload: cannot open file"); return NULL; }
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); xfer_notice(ctx, 2, "upload: not a regular file"); return NULL; }
    long sz = ftell(fp);
    if (sz < 0 || (unsigned long long)sz > OCW_MAX_ATTACHMENT_SIZE) {
        fclose(fp); xfer_notice(ctx, 2, "upload: file too large"); return NULL;
    }
    rewind(fp);
    *size = (uint64_t)sz;
    return fp;
}

/* POST_FILES: start uploading the file `ffile` names, or the in-memory item
 * held in its place. */
static void files_next(disp_ctx *ctx) {
    oca_cmd *c = ctx->xq->active;
    unsigned f = ctx->xq->ffile;
    if (c->mem[f]) {
        const char *name = c->paths[f];
        begin_upload(ctx, c->channel_id, name, mime_for(name), c->mem[f], c->mem_len[f], 4, c->alts[f]);
        return;
    }
    uint64_t sz = 0;
    FILE *fp = open_upload(ctx, c->paths[ctx->xq->ffile], &sz);
    if (!fp) return;
    const char *name = path_basename(c->paths[ctx->xq->ffile]);
    ctx->xfer->fp = fp;
    begin_upload(ctx, c->channel_id, name, mime_for(name), NULL, sz, 4, c->alts[ctx->xq->ffile]);
}

/* Start the active job. Whatever leaves the transfer idle has already finished,
 * with its notice sent; xq_pump then retires it. */
static void xq_start(disp_ctx *ctx) {
    oca_cmd *c = ctx->xq->active;
    xfer_entry *x = ctx->xfer;
    if (c->type == OCA_CMD_UPLOAD) {
        uint64_t sz = 0;
        FILE *fp = open_upload(ctx, c->body, &sz);
        if (!fp) return;
        const char *name = path_basename(c->body);
        x->fp = fp;
        begin_upload(ctx, c->channel_id, name, mime_for(name), NULL, sz,
                     (uint8_t)(c->op == 1 ? 1 : c->op == 2 ? 2 : 0), NULL);
        if (x->mode && x->purpose == 2 && c->body2) snprintf(x->ename, sizeof x->ename, "%s", c->body2);
    } else if (c->type == OCA_CMD_FETCH) {
        /* op 1: a video message, fetched whole into memory under the attachment
         * ceiling rather than the thumbnail one (ARCH-88: nothing on disk). */
        begin_download(ctx, c->message_id, NULL, c->op == 1 ? (size_t)OCW_MAX_ATTACHMENT_SIZE : INLINE_MAX, NULL);
    } else if (c->type == OCA_CMD_FETCH_PREVIEW) {
        begin_preview(ctx, c->message_id, (uint8_t)c->op);
        ctx->xfer->pdf = c->pdf;
    } else if (c->type == OCA_CMD_FETCH_PAGE) {
        begin_page(ctx, c->message_id, c->page);
    } else if (c->type == OCA_CMD_DOWNLOAD) {
        FILE *fp = fopen(c->body, "wb");
        if (!fp) { xfer_notice(ctx, 2, "download: cannot create file"); return; }
        const char *slash = strrchr(c->body, '/');
        begin_download(ctx, c->message_id, fp, 0, slash ? slash + 1 : c->body);
    } else if (c->type == OCA_CMD_EXPORT) {
        FILE *fp = fopen(c->body, "wb");
        if (!fp) { xfer_notice(ctx, 2, "export: cannot create file"); return; }
        begin_export(ctx, c->message_id, fp, c->body);
    } else if (c->type == OCA_CMD_LISTEN_FETCH) {
        begin_listen(ctx, c->message_id);
    } else if (c->type == OCA_CMD_VOICE_PREVIEW) {
        begin_voice_preview(ctx, c->body, c->message_id);
    } else if (c->type == OCA_CMD_POST_FILES) {
        /* From the first file every time, a restart after a lost link included:
         * what an earlier connection finished was never posted, and the daemon
         * reclaims an upload no message took (ARCH-77). */
        ctx->xq->ffile = 0;
        files_next(ctx);
    } else if (c->type == OCA_CMD_POST_VIDEO) {
        ctx->xq->vstage = 0; ctx->xq->vposter = ctx->xq->vvideo = ctx->xq->vtranscript = 0;
        char pname[128];
        snprintf(pname, sizeof pname, "%s.jpg", c->body2 ? c->body2 : "video-message");
        begin_upload(ctx, c->channel_id, pname, "image/jpeg", c->blob2, c->blob2_len, 3, NULL);
    } else if (c->type == OCA_CMD_POST_SNIPPET) {
        /* A snippet (REQ-226): its text, then its title and language, then the
         * message carrying it -- the video message's last two steps. */
        ctx->xq->vstage = 0; ctx->xq->vposter = ctx->xq->vvideo = 0;
        char sname[OCW_SNIPPET_TITLE_MAX + 8];
        snprintf(sname, sizeof sname, "%s.txt", (c->body2 && c->body2[0]) ? c->body2 : "snippet");
        begin_upload(ctx, c->channel_id, sname, "text/plain", c->blob, c->blob_len, 5, NULL);
    } else if (c->type == OCA_CMD_POST_AUDIO_CLIP) {
        /* An audio clip (REQ-273): its file, then its length, then the message. */
        ctx->xq->vstage = 0; ctx->xq->vposter = ctx->xq->vvideo = 0;
        char aname[128];
        snprintf(aname, sizeof aname, "%s.m4a", c->body2 ? c->body2 : "audio-clip");
        begin_upload(ctx, c->channel_id, aname, "audio/mp4", c->blob, c->blob_len, 6, NULL);
    }
}

/* A fetch into memory that ended with no bytes, however it did -- refused,
 * damaged, too large: said, so that whoever waits for it waits for nothing.
 * This is the one way out but the bytes themselves; a lost connection is not
 * an end (xq_requeue). */
static void fetch_answer(disp_ctx *ctx) {
    xqueue *q = ctx->xq;
    const oca_cmd *c = q->active;
    if (q->answered || q->dropped) return;
    if (c->type != OCA_CMD_FETCH && c->type != OCA_CMD_FETCH_PREVIEW && c->type != OCA_CMD_FETCH_PAGE) return;
    oca_ev *e = oca_ev_new(OCA_EV_ATTACHMENT_DATA);
    if (!e) return;
    e->message_id = c->message_id;
    e->op = c->type == OCA_CMD_FETCH ? 0 : c->op;
    e->parent_id = c->page;
    oca_queue_push(ctx->to_ui, e);
}

/* Retire a finished job and start the next. Called whenever the transfer may
 * have gone idle: after the command queue drains and after server frames. */
static void xq_pump(disp_ctx *ctx) {
    xqueue *q = ctx->xq;
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    /* All that was sent of it answered: held, or now let go. */
    if (ctx->xfer->mode == 1 && ctx->xfer->id && ctx->xfer->next_seq == ctx->xfer->acked_seq && !upload_held(ctx->xfer)) upload_pump(ctx);
#endif
    while (ctx->xfer->mode == 0 && !q->unsent) {
        if (q->active) { fetch_answer(ctx); oca_cmd_free(q->active); q->active = NULL; }
        q->answered = q->dropped = 0;
        if (q->n == 0) return;
        q->active = q->q[0];
        memmove(q->q, q->q + 1, (q->n - 1) * sizeof *q->q);
        q->n--;
        xq_start(ctx);
    }
}

/* Queue a transfer command, taking ownership. A fetch already waiting or
 * running for the same attachment is not queued twice: frontends ask again on
 * every frame until the bytes arrive. */
static void xq_add(xqueue *q, oca_cmd *c) {
    if (c->type == OCA_CMD_FETCH_PREVIEW || c->type == OCA_CMD_FETCH_PAGE) {
        int dup = q->active && !q->dropped && q->active->type == c->type && q->active->message_id == c->message_id &&
                  q->active->op == c->op && q->active->page == c->page;
        for (size_t i = 0; i < q->n && !dup; i++)
            dup = q->q[i]->type == c->type && q->q[i]->message_id == c->message_id && q->q[i]->op == c->op &&
                  q->q[i]->page == c->page;
        if (dup) { oca_cmd_free(c); return; }
    }
    if (c->type == OCA_CMD_FETCH) {
        if (q->active && q->active->type == OCA_CMD_FETCH && q->active->message_id == c->message_id &&
            q->active->op >= c->op) { oca_cmd_free(c); return; }
        for (size_t i = 0; i < q->n; i++)
            if (q->q[i]->type == OCA_CMD_FETCH && q->q[i]->message_id == c->message_id) {
                if (c->op > q->q[i]->op) q->q[i]->op = c->op;
                oca_cmd_free(c);
                return;
            }
    }
    /* Room in both for every job there is, so that moving one between them, or back, cannot fail. */
    size_t all = q->n + q->n_sent + (q->active ? 1 : 0) + 1;
    if (all > q->cap) {
        size_t cap = q->cap ? q->cap * 2 : 16;
        oca_cmd **nq = realloc(q->q, cap * sizeof *nq);
        if (nq) q->q = nq;
        oca_cmd **ns = nq ? realloc(q->sent, cap * sizeof *ns) : NULL;
        if (!ns) { oca_cmd_free(c); return; }
        q->sent = ns; q->cap = cap;
    }
    gen_idem(c->idem);
    q->q[q->n++] = c;
}

static void xq_front(xqueue *q, oca_cmd *c) {
    memmove(q->q + 1, q->q, q->n * sizeof *q->q);
    q->q[0] = c;
    q->n++;
}

/* Put the running job back at the front, and before it the posts whose message
 * was not answered: their connection is gone, so they start over on the next
 * one. A post that did arrive is known there by its token. */
static void xq_requeue(xqueue *q) {
    q->unsent = 0;
    if (q->active) {
        q->answered = 0;
        if (q->dropped) { oca_cmd_free(q->active); q->dropped = 0; }
        else xq_front(q, q->active);
        q->active = NULL;
    }
    while (q->n_sent) xq_front(q, q->sent[--q->n_sent]);
}

/* Dispatch every buffered server frame into UI events. Returns 0 to keep the
 * connection, -1 to drop it. */
/* A message body for the UI: an encrypted DM's opened here first (PRIVATE-DM.md). */
static char *body_for_ui(disp_ctx *ctx, uint64_t channel_id, ocw_slice b) {
    if (ctx->pdm && oca_pdm_is_e2e(ctx->pdm, channel_id)) return oca_pdm_unseal(ctx->pdm, channel_id, b.ptr, b.len);
    char *s = malloc(b.len + 1);
    if (s) { if (b.len) memcpy(s, b.ptr, b.len); s[b.len] = '\0'; }
    return s;
}

/* An encrypted DM whose session is on another of this person's devices: not
 * shown here, as nothing in it can be read here. */
static int e2e_elsewhere(disp_ctx *ctx, uint64_t channel_id) {
    return ctx->pdm && oca_pdm_is_e2e(ctx->pdm, channel_id) && !oca_pdm_holds(ctx->pdm, channel_id);
}

static int dispatch(ocw_framebuf *fb, oca_queue *to_ui, disp_ctx *ctx) {
    for (;;) {
        const uint8_t *frame; size_t flen;
        int r = ocw_framebuf_next(fb, &frame, &flen);
        if (r == 0) return 0;
        if (r < 0)  return -1;
        ocw_header hdr; ocw_rbuf p;
        if (ocw_parse_frame(frame, flen, &hdr, &p) != OCW_OK) return -1;

        /* The version stamped on the frame must be the one this session
         * negotiated. Dropping the connection is the whole of the response: a
         * payload in a layout we did not agree to has no correct reading, and
         * decoding it anyway is what turns a version disagreement into a
         * mystery "connection lost" further down. */
        if (hdr.version != ctx->version) {
            push_err_ex(ctx->to_ui, OCA_CERR_PROTOCOL, 0, "server sent a frame with an unnegotiated protocol version");
            return -1;
        }

        /* Calls (REQ-150, ARCH-113): the call module answers its own frames. */
        if (ctx->calls) {
            int cr = oca_callsig_frame(ctx->calls, hdr.msg_type, &p, ctx->host, ctx_write, ctx, to_ui);
            if (cr < 0) return -1;
            if (cr > 0) continue;
        }
        /* Private DMs (PRIVATE-DM.md): likewise. */
        if (ctx->pdm) {
            int pr = oca_pdm_frame(ctx->pdm, hdr.msg_type, &p, ctx_write, ctx, to_ui);
            if (pr < 0) return -1;
            if (pr > 0) continue;
        }

        /* A held message waits only for its own ACTION, with its forward
         * allowed in between; any other frame means it was not live. */
        if (ctx->holding && hdr.msg_type != OCW_MSG_ACTION && hdr.msg_type != OCW_MSG_FORWARD)
            held_release(ctx, to_ui);

        if (hdr.msg_type == OCW_MSG_ACTION) {
            ocw_action ac;
            if (ocw_decode_action(&p, &ac) != OCW_OK) return -1;
            if (ctx->holding && ac.message_id == ctx->held_id) {
                /* The held message is the first thing held. */
                oca_ev *m = ctx->held->head ? (oca_ev *)ctx->held->head->item : NULL;
                if (m) ev_set_action(m, &ac);
                held_release(ctx, to_ui);
            } else {
                if (ctx->holding) held_release(ctx, to_ui);
                oca_ev *e = oca_ev_new(OCA_EV_ACTION);
                if (e) {
                    e->channel_id = ac.channel_id;
                    e->message_id = ac.message_id;
                    e->author_id  = ac.actor_id;
                    ev_set_action(e, &ac);
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_BROADCAST) {
            ocw_broadcast b;
            if (ocw_decode_broadcast(&p, &b) != OCW_OK) return -1;
            if (e2e_elsewhere(ctx, b.channel_id)) continue;
            oca_queue *out = held_begin(ctx, to_ui, b.message_id);
            oca_ev *e = oca_ev_new(OCA_EV_MESSAGE);
            if (e) {
                e->channel_id = b.channel_id;
                e->author_id = b.author_id;
                e->message_id = b.message_id;
                e->server_time = b.server_time;
                e->msg_kind = b.kind;
                e->call_id = b.call_id;          /* a call's message: which call (CALLS.md §1) */
                e->parent_id = b.parent_id;      /* a thread reply also in the main scroll (REQ-062) */
                e->broadcast_stored = b.broadcast_stored;
                slice_into(e->via, sizeof e->via, b.via);   /* an AI client's post (AUTH.md §8.13) */
                if (b.author_name.len) {
                    size_t an = b.author_name.len < sizeof e->author_name - 1
                                    ? b.author_name.len : sizeof e->author_name - 1;
                    memcpy(e->author_name, b.author_name.ptr, an);
                    e->author_name[an] = '\0';
                }
                slice_into(e->author_icon, sizeof e->author_icon, b.author_icon);   /* an app's own icon */
                e->body = body_for_ui(ctx, b.channel_id, b.body);
                oca_queue_push(out, e);
                /* Trailing attachment metadata (REQ-140): fold each onto the message. */
                push_attachments(out, b.channel_id, b.message_id, b.attach, b.n_attach);
            }
            if (ctx && ctx->hw) hwtab_note(ctx->hw, b.channel_id, b.message_id);
            /* Cache the message so a relaunch shows it instantly (ARCH-45/46). */
            if (ctx && ctx->store) {
                char an[64]; size_t al = b.author_name.len < sizeof an - 1 ? b.author_name.len : sizeof an - 1;
                memcpy(an, b.author_name.ptr, al); an[al] = '\0';
                char *cb = malloc(b.body.len + 1);
                if (cb) {
                    memcpy(cb, b.body.ptr, b.body.len); cb[b.body.len] = '\0';
                    free(cb);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_MSG_RESTORED) {
            /* A delete taken back (REQ-052): the message whole, over its
             * tombstone, then its files folded on as a BROADCAST's are. */
            ocw_broadcast b;
            if (ocw_decode_broadcast(&p, &b) != OCW_OK) return -1;
            if (e2e_elsewhere(ctx, b.channel_id)) continue;
            oca_queue *out = held_begin(ctx, to_ui, b.message_id);
            oca_ev *e = oca_ev_new(OCA_EV_RESTORE);
            if (e) {
                e->channel_id = b.channel_id;
                e->author_id = b.author_id;
                e->message_id = b.message_id;
                e->server_time = b.server_time;
                e->broadcast_stored = b.broadcast_stored;
                e->body = body_for_ui(ctx, b.channel_id, b.body);
                oca_queue_push(out, e);
                push_attachments(out, b.channel_id, b.message_id, b.attach, b.n_attach);
            }
        } else if (hdr.msg_type == OCW_MSG_CHANNEL_LIST) {
            ocw_channel_list_entry ents[OCW_CHANNEL_LIST_PAGE]; uint16_t count = 0;
            if (ocw_decode_channel_list(&p, ents, OCW_CHANNEL_LIST_PAGE, &count) != OCW_OK) return -1;
            if (count > OCW_CHANNEL_LIST_PAGE) count = OCW_CHANNEL_LIST_PAGE;
            for (uint16_t i = 0; i < count; i++) {
                if (ctx->pdm) oca_pdm_channel(ctx->pdm, ents[i].channel_id, ents[i].e2e);
                if (e2e_elsewhere(ctx, ents[i].channel_id)) continue;
                oca_ev *e = oca_ev_new(OCA_EV_CHANNEL);
                if (!e) continue;
                e->channel_id = ents[i].channel_id;
                e->e2e = ents[i].e2e;
                e->visit_known = 1;
                e->last_visit = ents[i].last_visit;
                e->may_leave = ents[i].may_leave;
                e->ch_post_policy = ents[i].post_policy;
                e->ch_closed = ents[i].closed;
                e->ch_call_policy = ents[i].call_policy;
                e->ch_hidden_tabs = ents[i].hidden_tabs;
                e->ch_members_known = 1;
                e->ch_members = ents[i].member_count;
                e->status = ents[i].joined;
                e->op = ents[i].kind;
                e->is_public = ents[i].is_public;
                /* Sidebar ordering + badging without a local cache (ARCH-88). */
                e->server_time = ents[i].last_message_at;
                e->count = ents[i].unread;
                if (ents[i].kind == OCW_CHANNEL_KIND_DM) e->user_id = ents[i].peer_id;
                e->n_peers = ents[i].n_peers;                       /* REQ-056 */
                for (uint16_t k = 0; k < ents[i].n_peers && k < 9; k++)
                    e->peers[k] = ents[i].peers[k];
                e->body = malloc(ents[i].name.len + 1);
                if (e->body) { memcpy(e->body, ents[i].name.ptr, ents[i].name.len); e->body[ents[i].name.len] = '\0'; }
                e->archived = ents[i].archived;
                e->created_at = ents[i].created_at;
                e->preview_author = ents[i].preview_author;
                e->action = ents[i].preview_action;   /* REQ-058 */
                e->preview = malloc(ents[i].preview.len + 1);
                if (e->preview) {
                    if (ents[i].preview.len) memcpy(e->preview, ents[i].preview.ptr, ents[i].preview.len);
                    e->preview[ents[i].preview.len] = '\0';
                }
                e->topic = malloc(ents[i].topic.len + 1);
                if (e->topic) { memcpy(e->topic, ents[i].topic.ptr, ents[i].topic.len); e->topic[ents[i].topic.len] = '\0'; }
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_WORKSPACE_INFO) {
            ocw_workspace_info wi;
            if (ocw_decode_workspace_info(&p, &wi) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_WORKSPACE_INFO);
            if (e) {
                e->status = wi.deployment_mode;
                e->count  = wi.max_users;
                e->op     = wi.call_max;
                e->ws_mode = wi.mode;
                e->size    = wi.max_video_size;
                if (wi.audience.len < sizeof e->ws_audience) {
                    memcpy(e->ws_audience, wi.audience.ptr, wi.audience.len);
                    e->ws_audience[wi.audience.len] = '\0';
                }
                e->body = malloc(wi.workspace_name.len + 1);
                if (e->body) { memcpy(e->body, wi.workspace_name.ptr, wi.workspace_name.len); e->body[wi.workspace_name.len] = '\0'; }
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_SERVER_BUILD) {
            ocw_server_build sb;
            if (ocw_decode_server_build(&p, &sb) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_SERVER_BUILD);
            if (e) {
                e->body = malloc(sb.build.len + 1);
                if (e->body) { memcpy(e->body, sb.build.ptr, sb.build.len); e->body[sb.build.len] = '\0'; }
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_WORKSPACE_ADDRESS) {
            /* The workspace's address now: one that moved still answers at the old
             * one for a while. File it under the new one, and dial that next time. */
            ocw_workspace_address wa;
            if (ocw_decode_workspace_address(&p, &wa) != OCW_OK) return -1;
            char address[256], key[288];
            slice_to_buf(wa.address, address, sizeof address);
            if (ctx->rekey && oca_workspace_move(ctx->store, ctx->rekey, address, key, sizeof key)) {
                snprintf(ctx->rekey, 288, "%s", key);
                if (ctx->sni) snprintf(ctx->sni, 288, "%s", key);
                oca_ev *e = oca_ev_new(OCA_EV_WORKSPACE_MOVED);
                if (e) {
                    e->body = strdup(key);
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_SEARCH_CHANNEL_INFO) {
            ocw_search_channel_info si;
            if (ocw_decode_search_channel_info(&p, &si) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_SEARCH_CHANNEL_INFO);
            if (e) {
                e->channel_id = si.channel_id;
                e->body = slice_dup(si.query);
                e->op = si.scope;
                e->user_id = si.creator_id;
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_CHANNEL_INFO) {
            ocw_channel_info ci;
            if (ocw_decode_channel_info(&p, &ci) == OCW_OK) {
                if (ctx->pdm) oca_pdm_channel(ctx->pdm, ci.channel_id, ci.e2e);
                /* One of mine just made: a name is one channel's, and I made it. */
                int mine = -1;
                for (int i = 0; ctx->obox && ctx->pp && ci.kind == OCW_CHANNEL_KIND && ci.creator_id == ctx->pp->me && i < ctx->obox->n_making && mine < 0; i++)
                    if (strlen(ctx->obox->making[i]) == ci.name.len && memcmp(ctx->obox->making[i], ci.name.ptr, ci.name.len) == 0) mine = i;
                oca_ev *e = e2e_elsewhere(ctx, ci.channel_id) ? NULL : oca_ev_new(OCA_EV_CHANNEL);   /* add/update the channel */
                if (e) {
                    e->channel_id = ci.channel_id;
                    e->e2e = ci.e2e;
                    e->ch_post_policy = ci.post_policy;
                    e->ch_closed = 2;                       /* CHANNEL_INFO does not say */
                    e->ch_call_policy = ci.call_policy;
                    e->ch_hidden_tabs = ci.hidden_tabs;
                    e->status = ci.joined;
                    e->op = ci.kind;
                    e->is_public = ci.is_public;
                    e->user_id = ci.peer_id;           /* DM peer, if any */
                    e->n_peers = ci.n_peers;                        /* REQ-056 */
                    for (uint16_t k = 0; k < ci.n_peers && k < 9; k++)
                        e->peers[k] = ci.peers[k];
                    e->body = malloc(ci.name.len + 1);
                    if (e->body) { memcpy(e->body, ci.name.ptr, ci.name.len); e->body[ci.name.len] = '\0'; }
                    e->archived = ci.archived;
                    e->created_at = ci.created_at;
                    e->topic = malloc(ci.topic.len + 1);
                    if (e->topic) { memcpy(e->topic, ci.topic.ptr, ci.topic.len); e->topic[ci.topic.len] = '\0'; }
                    /* Who made it and who runs it (REQ-036b): only this frame
                     * says, so only it sets them. */
                    e->ch_managers_known = 1;
                    e->ch_creator = ci.creator_id;
                    if (ci.n_managers && (e->ids = calloc(ci.n_managers, sizeof *e->ids)) != NULL) {
                        for (uint16_t k = 0; k < ci.n_managers; k++) e->ids[k] = ci.managers[k];
                        e->n_ids = ci.n_managers;
                    }
                    oca_queue_push(to_ui, e);
                }
                if (mine >= 0) made(ctx->obox, to_ui, mine, ci.channel_id, 0);   /* after it, so the model has it */
            }
        } else if (hdr.msg_type == OCW_MSG_SUMMARY) {
            ocw_summary sm;
            if (ocw_decode_summary(&p, &sm) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_SUMMARY);
                if (e) {
                    e->req_id = sm.req_id;
                    e->status = sm.status;
                    e->summary_id = sm.summary_id;
                    e->channel_id = sm.channel_id;
                    e->span_start = sm.start_ms;
                    e->span_end = sm.end_ms;
                    e->body = malloc(sm.body.len + 1);
                    if (e->body) {
                        memcpy(e->body, sm.body.ptr, sm.body.len);
                        e->body[sm.body.len] = '\0';
                    }
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_MAIL_ADDRESS_INFO) {
            ocw_mail_address_info a;
            oca_ev *e = ocw_decode_mail_address_info(&p, &a) == OCW_OK ? oca_ev_new(OCA_EV_MAIL_ADDRESS) : NULL;
            if (e) {
                e->channel_id = a.channel_id;
                e->mail_sources = a.sources; e->mail_on = a.on; e->mail_policy = a.policy;
                e->body = strndup((const char *)a.address.ptr, a.address.len);
                e->mail_allow = strndup((const char *)a.allow.ptr, a.allow.len);
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_EMAIL_PREFS) {
            ocw_email_prefs pr;
            oca_ev *e = ocw_decode_email_prefs(&p, &pr) == OCW_OK ? oca_ev_new(OCA_EV_EMAIL_PREFS) : NULL;
            if (e) { e->email = pr; oca_queue_push(to_ui, e); }
        } else if (hdr.msg_type == OCW_MSG_RECAP) {
            ocw_recap rc;
            if (ocw_decode_recap(&p, &rc) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_RECAP);
                if (e) {
                    e->recap_time = rc.time_min;
                    e->recap_days = rc.days;
                    e->tz_offset_min = rc.tz_offset_min;
                    if (rc.count && (e->ids = calloc(rc.count, sizeof *e->ids)) != NULL) {
                        for (uint8_t k = 0; k < rc.count; k++) e->ids[k] = rc.channels[k];
                        e->n_ids = rc.count;
                    }
                    oca_queue_push(to_ui, e);
                }
                /* This machine's offset is not what the recap keeps (a move, a
                 * change of the clocks): sent again, so it comes at the person's time. */
                int off = ocs_utc_offset_min();
                if (rc.count && off != rc.tz_offset_min && ctx && ctx->link) {
                    rc.tz_offset_min = (int16_t)off;
                    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
                    if (ocw_encode_recap(&w, OCW_PROTOCOL_VERSION, OCW_MSG_RECAP_SET, &rc) == OCW_OK)
                        (void)write_all(ctx->link, buf, w.len, ctx->stop);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_SUMMARY_QUEUED) {
            ocw_summary_queued sq;
            if (ocw_decode_summary_queued(&p, &sq) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_SUMMARY_QUEUED);
                if (e) {
                    e->req_id = sq.req_id;
                    e->count = sq.position;
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_SUMMARY_READY) {
            ocw_summary_ready rd;
            if (ocw_decode_summary_ready(&p, &rd) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_SUMMARY_READY);
                if (e) {
                    e->summary_id = rd.notice_id;
                    e->channel_id = rd.channel_id;
                    e->sum_scope = rd.scope;
                    e->status = rd.status;
                    e->span_start = rd.start_ms;
                    e->span_end = rd.end_ms;
                    e->made_at = rd.made_at_ms;
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_MESSAGE_VERSIONS) {
            ocw_message_version mv[OCW_MAX_MESSAGE_VERSIONS];
            ocw_message_versions m;
            if (ocw_decode_message_versions(&p, &m, mv, OCW_MAX_MESSAGE_VERSIONS) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_MESSAGE_VERSIONS);
                oca_versions *v = e ? calloc(1, sizeof *v) : NULL;
                if (v) {
                    v->channel_id = m.channel_id;
                    v->message_id = m.message_id;
                    for (uint16_t i = 0; i < m.count && v->n < OCA_MAX_VERSIONS; i++) {
                        char *b = body_for_ui(ctx, m.channel_id, mv[i].body);   /* opened, in an encrypted DM */
                        if (!b) b = strdup("");
                        if (!b) break;
                        v->replaced_at[v->n] = mv[i].replaced_at;
                        v->body[v->n++] = b;
                    }
                    e->versions = v;
                    oca_queue_push(to_ui, e);
                } else if (e) oca_ev_free(e);
            }
        } else if (hdr.msg_type == OCW_MSG_REMINDERS) {
            static ocw_reminder_entry re[OCW_MAX_REMINDERS];
            uint16_t n = 0;
            if (ocw_decode_reminders(&p, re, OCW_MAX_REMINDERS, &n) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_REMINDERS);
                if (e) {
                    e->rems = n ? calloc(n, sizeof *e->rems) : NULL;
                    for (uint16_t i = 0; e->rems && i < n; i++) {
                        oca_reminder *o = &e->rems[i];
                        o->id = re[i].reminder_id; o->target_user = re[i].target_user_id;
                        o->target_channel = re[i].target_channel_id; o->message_id = re[i].message_id;
                        o->next_at = re[i].next_at_ms; o->repeat = re[i].repeat;
                        size_t l = re[i].text.len < OCW_REMINDER_TEXT_MAX ? re[i].text.len : OCW_REMINDER_TEXT_MAX;
                        memcpy(o->text, re[i].text.ptr, l); o->text[l] = '\0';
                    }
                    e->n_rems = e->rems ? n : 0;
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_DELETED_FILES) {
            static ocw_deleted_file df[OCW_MAX_DELETED_FILES];
            uint16_t n = 0;
            if (ocw_decode_deleted_files(&p, df, OCW_MAX_DELETED_FILES, &n) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_DELETED_FILES);
                if (e) {
                    e->dfiles = n ? calloc(n, sizeof *e->dfiles) : NULL;
                    for (uint16_t i = 0; e->dfiles && i < n; i++) {
                        oca_deleted_file *o = &e->dfiles[i];
                        o->id = df[i].attachment_id; o->channel_id = df[i].channel_id; o->size = df[i].size;
                        o->deleted_at = df[i].deleted_at; o->deleted_by = df[i].deleted_by; o->uploader = df[i].uploader_id;
                        size_t l = df[i].filename.len < sizeof o->name - 1 ? df[i].filename.len : sizeof o->name - 1;
                        memcpy(o->name, df[i].filename.ptr, l); o->name[l] = '\0';
                    }
                    e->n_dfiles = e->dfiles ? n : 0;
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_LINKIFIERS) {
            static ocw_linkifier_entry le[OCW_MAX_LINKIFIERS];
            uint16_t n = 0;
            if (ocw_decode_linkifiers(&p, le, OCW_MAX_LINKIFIERS, &n) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_LINKIFIERS);
                if (e) {
                    e->lks = n ? calloc(n, sizeof *e->lks) : NULL;
                    for (uint16_t i = 0; e->lks && i < n; i++) {
                        oca_linkifier *o = &e->lks[i];
                        o->id = le[i].linkifier_id; o->position = le[i].position;
                        size_t a = le[i].pattern.len < sizeof o->pattern - 1 ? le[i].pattern.len : sizeof o->pattern - 1;
                        size_t b = le[i].address.len < sizeof o->address - 1 ? le[i].address.len : sizeof o->address - 1;
                        memcpy(o->pattern, le[i].pattern.ptr, a); o->pattern[a] = '\0';
                        memcpy(o->address, le[i].address.ptr, b); o->address[b] = '\0';
                    }
                    e->n_lks = e->lks ? n : 0;
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_CHANNEL_DESCRIPTION) {
            ocw_channel_description cd;
            if (ocw_decode_channel_description(&p, &cd) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_CHANNEL_DESCRIPTION);
                if (e) {
                    e->channel_id = cd.channel_id;
                    e->body = malloc(cd.description.len + 1);
                    if (e->body) {
                        memcpy(e->body, cd.description.ptr, cd.description.len);
                        e->body[cd.description.len] = '\0';
                    }
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_USER_LIST) {
            ocw_user_list_entry ue[512]; uint16_t count = 0;
            if (ocw_decode_user_list(&p, ue, 512, &count) != OCW_OK) return -1;
            if (count > 512) count = 512;
            for (uint16_t i = 0; i < count; i++) {
                oca_ev *e = oca_ev_new(OCA_EV_USER);
                if (!e) continue;
                e->user_id = ue[i].user_id;
                e->status = ue[i].role;
                e->op = ue[i].disabled;
                e->message_id = ue[i].avatar_id;      /* */
                e->body = malloc(ue[i].display_name.len + 1);
                if (e->body) { memcpy(e->body, ue[i].display_name.ptr, ue[i].display_name.len); e->body[ue[i].display_name.len] = '\0'; }
                /* REQ-289: the profile fields now travel with the roster, so a
                 * client knows them for EVERYONE rather than only for itself.
                 * Fixed-size copies, as oca_member holds them. */
                {
                    size_t n2 = ue[i].title.len < sizeof e->pf_title - 1 ? ue[i].title.len : sizeof e->pf_title - 1;
                    if (n2) memcpy(e->pf_title, ue[i].title.ptr, n2);
                    e->pf_title[n2] = '\0';
                }
                {
                    size_t n2 = ue[i].timezone.len < sizeof e->pf_tz - 1 ? ue[i].timezone.len : sizeof e->pf_tz - 1;
                    if (n2) memcpy(e->pf_tz, ue[i].timezone.ptr, n2);
                    e->pf_tz[n2] = '\0';
                }
                {
                    size_t n2 = ue[i].status_emoji.len < sizeof e->emoji - 1 ? ue[i].status_emoji.len : sizeof e->emoji - 1;
                    if (n2) memcpy(e->emoji, ue[i].status_emoji.ptr, n2);
                    e->emoji[n2] = '\0';
                }
                {
                    size_t n2 = ue[i].status_text.len < sizeof e->author_name - 1 ? ue[i].status_text.len : sizeof e->author_name - 1;
                    if (n2) memcpy(e->author_name, ue[i].status_text.ptr, n2);
                    e->author_name[n2] = '\0';
                }
                {
                    size_t n2 = ue[i].full_name.len < sizeof e->pf_full_name - 1 ? ue[i].full_name.len : sizeof e->pf_full_name - 1;
                    if (n2) memcpy(e->pf_full_name, ue[i].full_name.ptr, n2);
                    e->pf_full_name[n2] = '\0';
                }
                {
                    size_t n2 = ue[i].pronouns.len < sizeof e->pf_pronouns - 1 ? ue[i].pronouns.len : sizeof e->pf_pronouns - 1;
                    if (n2) memcpy(e->pf_pronouns, ue[i].pronouns.ptr, n2);
                    e->pf_pronouns[n2] = '\0';
                }
                {
                    size_t n2 = ue[i].voice_id.len < sizeof e->pf_voice - 1 ? ue[i].voice_id.len : sizeof e->pf_voice - 1;
                    if (n2) memcpy(e->pf_voice, ue[i].voice_id.ptr, n2);
                    e->pf_voice[n2] = '\0';
                }
                {
                    size_t n2 = ue[i].pronunciation.len < sizeof e->pf_pronunciation - 1 ? ue[i].pronunciation.len : sizeof e->pf_pronunciation - 1;
                    if (n2) memcpy(e->pf_pronunciation, ue[i].pronunciation.ptr, n2);
                    e->pf_pronunciation[n2] = '\0';
                }
                e->user_system = (ue[i].flags & OCW_USER_SYSTEM) != 0;
                e->user_agent = (ue[i].flags & OCW_USER_AGENT) != 0;
                e->user_bot = (ue[i].flags & OCW_USER_BOT) != 0;
                e->ooo_start = ue[i].ooo_start;
                e->ooo_end = ue[i].ooo_end;
                snprintf(e->ooo_message, sizeof e->ooo_message, "%.*s",
                         (int)ue[i].ooo_message.len, (const char *)ue[i].ooo_message.ptr);
                snprintf(e->ul_email, sizeof e->ul_email, "%.*s", (int)ue[i].email.len, (const char *)ue[i].email.ptr);
                e->ul_last_seen = ue[i].last_seen;
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_PRESENCE_UPDATE) {
            ocw_presence_update pu;
            if (ocw_decode_presence_update(&p, &pu) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_PRESENCE);
                /* `op` carries the do-not-disturb FACT (REQ-122): a second axis
                 * beside presence, not a status value — somebody can be online
                 * and paused, and folding it into `status` would make "away" and
                 * "do not disturb" the same thing. */
                if (e) { e->user_id = pu.user_id; e->status = pu.status; e->op = pu.dnd;
                         oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_MENTION_UNRESOLVED) {
            /* REQ-287. Flattened to a display string here rather than in the
             * frontend, so the TUI and the GUI phrase it the same way — the same
             * reason oca_model_dm_title exists. The ids travel alongside, because
             * "add them" needs the person, not the text. */
            ocw_mention_unresolved mu;
            if (ocw_decode_mention_unresolved(&p, &mu) == OCW_OK && mu.count) {
                oca_ev *e = oca_ev_new(OCA_EV_MENTION_UNRESOLVED);
                if (e) {
                    e->channel_id = mu.channel_id;
                    e->message_id = mu.message_id;
                    e->status = (uint8_t)((mu.can_add ? 1 : 0) | (mu.is_private ? 2 : 0));
                    char names[256]; size_t at = 0;
                    for (uint16_t i = 0; i < mu.count && i < 9; i++) {
                        e->peers[i] = mu.who[i].user_id;
                        e->n_peers  = (uint16_t)(i + 1);
                        at += (size_t)snprintf(names + at, sizeof names - at, "%s%s",
                                               at ? ", " : "", mu.who[i].name);
                        if (at >= sizeof names - 1) break;
                    }
                    e->body = strdup(names);
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_MEMBER_ENTRY) {
            ocw_member_entry me;
            if (ocw_decode_member_entry(&p, &me) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_CHAN_MEMBER);
                if (e) {
                    e->channel_id  = me.channel_id;
                    e->user_id     = me.user_id;
                    e->status      = me.role;
                    e->server_time = me.joined_at;
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_MEMBERS) {
            ocw_members mm;
            if (ocw_decode_members(&p, &mm) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_CHAN_MEMBERS_END);
                if (e) { e->channel_id = mm.channel_id; e->count = mm.count; oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_FILE_ENTRY) {
            ocw_file_entry fe;
            if (ocw_decode_file_entry(&p, &fe) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_FILE);
                if (e) {
                    e->attach_id   = fe.attachment_id;
                    e->channel_id  = fe.channel_id;
                    e->message_id  = fe.message_id;
                    e->author_id   = fe.uploader_id;
                    e->size        = fe.size;
                    e->server_time = fe.created_at;
                    e->reclaimed   = fe.reclaimed;
                    e->media_kind  = fe.media_kind;
                    e->duration_ms = fe.duration_ms;
                    size_t mn = fe.mime.len < sizeof e->mime - 1 ? fe.mime.len : sizeof e->mime - 1;
                    memcpy(e->mime, fe.mime.ptr, mn);
                    e->mime[mn] = '\0';
                    e->body = malloc(fe.filename.len + 1);
                    if (e->body) {
                        if (fe.filename.len) memcpy(e->body, fe.filename.ptr, fe.filename.len);
                        e->body[fe.filename.len] = '\0';
                    }
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_FILES) {
            ocw_files ff;
            if (ocw_decode_files(&p, &ff) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_FILES_END);
                if (e) { e->channel_id = ff.channel_id; e->count = ff.count;
                         e->status = ff.more; oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_SAVED_UPDATED) {
            ocw_saved_updated su;
            if (ocw_decode_saved_updated(&p, &su) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_SAVED_UPDATED);
                if (e) { e->message_id = su.message_id; e->op = su.op;
                         e->pinned_at = su.saved_at; e->remind_at = su.remind_at_ms;
                         e->done_at = su.done_at_ms;
                         oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_COLLAPSED_UPDATED) {
            ocw_set_collapsed sc;
            if (ocw_decode_set_collapsed(&p, &sc) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_COLLAPSED);
                if (e) { e->message_id = sc.message_id; e->op = sc.on; oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_SAVED_MSG) {
            ocw_saved_msg sm;
            if (ocw_decode_saved_msg(&p, &sm) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_SAVED_MSG);
                if (e) {
                    e->message_id = sm.message_id; e->channel_id = sm.channel_id;
                    e->author_id = sm.author_id;   e->server_time = sm.server_time;
                    e->pinned_at = sm.saved_at;
                    e->remind_at = sm.remind_at_ms;   /* REQ-283 */
                    e->done_at = sm.done_at_ms;       /* REQ-231 */
                    e->action = sm.action;   /* REQ-058 */
                    size_t an = sm.attach_name.len < sizeof e->author_name - 1
                              ? sm.attach_name.len : sizeof e->author_name - 1;
                    memcpy(e->author_name, sm.attach_name.ptr, an);
                    e->author_name[an] = '\0';
                    e->body = malloc(sm.body.len + 1);
                    if (e->body) { if (sm.body.len) memcpy(e->body, sm.body.ptr, sm.body.len);
                                   e->body[sm.body.len] = '\0'; }
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_DRAFT) {
            /* A list entry and a device-sync push are the same frame (ARCH-101),
             * so this fold does not care which prompted it. */
            ocw_draft d;
            if (ocw_decode_draft(&p, &d) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_DRAFT);
                if (e) {
                    e->channel_id  = d.channel_id;
                    e->message_id  = d.thread_root;
                    e->server_time = d.updated_ms;
                    e->body = malloc(d.body.len + 1);
                    if (e->body) { if (d.body.len) memcpy(e->body, d.body.ptr, d.body.len);
                                   e->body[d.body.len] = '\0'; }
                    /* Who the unaddressed draft was for (REQ-229). The wire has
                     * carried this since the frame existed; dropping it here is
                     * why coming back to the pane found the words and not the
                     * people. `topic` is the spare heap slot on this event. */
                    if (d.recipients.len) {
                        e->topic = malloc(d.recipients.len + 1);
                        if (e->topic) { memcpy(e->topic, d.recipients.ptr, d.recipients.len);
                                        e->topic[d.recipients.len] = '\0'; }
                    }
                    /* A named draft (REQ-223): its own, by id. */
                    if (d.name.len) {
                        e->draft_id = d.id;
                        e->draft_name = malloc(d.name.len + 1);
                        if (e->draft_name) { memcpy(e->draft_name, d.name.ptr, d.name.len);
                                             e->draft_name[d.name.len] = '\0'; }
                    }
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_SCHEDULED) {
            ocw_scheduled sc;
            if (ocw_decode_scheduled(&p, &sc) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_SCHEDULED);
                if (e) {
                    e->message_id  = sc.id;
                    e->channel_id  = sc.channel_id;
                    e->server_time = sc.send_at_ms;
                    e->op          = sc.state;
                    size_t fn = sc.fail_reason.len < sizeof e->author_name - 1
                              ? sc.fail_reason.len : sizeof e->author_name - 1;
                    memcpy(e->author_name, sc.fail_reason.ptr, fn);
                    e->author_name[fn] = '\0';
                    e->body = malloc(sc.body.len + 1);
                    if (e->body) { if (sc.body.len) memcpy(e->body, sc.body.ptr, sc.body.len);
                                   e->body[sc.body.len] = '\0'; }
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_SCHEDULED_LIST) {
            ocw_scheduled_list sl;
            if (ocw_decode_scheduled_list(&p, &sl) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_SCHEDULED_END);
                if (e) { e->count = sl.count; oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_DRAFTS) {
            ocw_drafts dl;
            if (ocw_decode_drafts(&p, &dl) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_DRAFTS_END);
                if (e) { e->count = dl.count; oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_TODO_ITEM) {
            ocw_todo_item ti;
            if (ocw_decode_todo_item(&p, &ti) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_TODO_ITEM);
                if (e) {
                    e->message_id = ti.id; e->due_at = ti.due_ms; e->remind_at = ti.remind_at_ms;
                    e->done_at = ti.done_at_ms; e->server_time = ti.created_at_ms; e->op = ti.deleted;
                    e->body = malloc(ti.text.len + 1);
                    if (e->body) { if (ti.text.len) memcpy(e->body, ti.text.ptr, ti.text.len); e->body[ti.text.len] = '\0'; }
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_TODOS) {
            uint32_t cnt = 0;
            (void)ocw_decode_todos(&p, &cnt);   /* the end of a listing: nothing more to do */
        } else if (hdr.msg_type == OCW_MSG_SAVED) {
            ocw_saved sv;
            if (ocw_decode_saved(&p, &sv) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_SAVED_END);
                if (e) { e->count = sv.count; oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_ACTIVITY_ENTRY) {
            ocw_activity_entry ae;
            if (ocw_decode_activity_entry(&p, &ae) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_ACTIVITY);
                if (e) {
                    e->status = ae.kind; e->message_id = ae.message_id;
                    e->channel_id = ae.channel_id; e->user_id = ae.actor_id;
                    e->server_time = ae.at;
                    e->action = ae.action;   /* REQ-058 */
                    e->body = malloc(ae.text.len + 1);
                    if (e->body) { if (ae.text.len) memcpy(e->body, ae.text.ptr, ae.text.len);
                                   e->body[ae.text.len] = '\0'; }
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_ACTIVITY) {
            ocw_activity ac;
            if (ocw_decode_activity(&p, &ac) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_ACTIVITY_END);
                if (e) { e->count = ac.count; e->pinned_at = ac.seen_at; oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_ALT_TEXT) {
            ocw_alt_text at;
            if (ocw_decode_alt_text(&p, &at) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_ALT_TEXT);
                if (e) {
                    e->channel_id = at.channel_id;
                    e->message_id = at.message_id;
                    e->parent_id  = at.attachment_id;
                    e->body = malloc(at.alt.len + 1);
                    if (e->body) { if (at.alt.len) memcpy(e->body, at.alt.ptr, at.alt.len); e->body[at.alt.len] = '\0'; }
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_BOOKMARKS) {
            static ocw_bookmarks bl;
            if (ocw_decode_bookmarks(&p, &bl) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_BOOKMARKS);
                if (e) {
                    e->channel_id = bl.channel_id;
                    if (bl.n) e->bms = calloc(bl.n, sizeof *e->bms);
                    for (uint16_t i = 0; e->bms && i < bl.n; i++) {
                        oca_bookmark *b = &e->bms[e->n_bms];
                        b->id = bl.items[i].id;
                        b->as_tab = bl.items[i].as_tab;
                        snprintf(b->title, sizeof b->title, "%.*s", (int)bl.items[i].title.len, (const char *)bl.items[i].title.ptr);
                        b->address = malloc(bl.items[i].address.len + 1);
                        if (!b->address) break;
                        memcpy(b->address, bl.items[i].address.ptr, bl.items[i].address.len);
                        b->address[bl.items[i].address.len] = '\0';
                        e->n_bms++;
                    }
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_CHANNEL_FEEDS) {
            ocw_channel_feed_entry fe[OCW_MAX_CHANNEL_FEEDS];
            uint16_t nf = 0; uint64_t fch = 0;
            if (ocw_decode_channel_feeds(&p, &fch, fe, OCW_MAX_CHANNEL_FEEDS, &nf) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_CHANNEL_FEEDS);
                if (e) {
                    e->channel_id = fch;
                    if (nf) e->feeds = calloc(nf, sizeof *e->feeds);
                    for (uint16_t i = 0; e->feeds && i < nf; i++) {
                        oca_feed *f = &e->feeds[e->n_feeds];
                        f->id = fe[i].feed_id;
                        snprintf(f->title, sizeof f->title, "%.*s", (int)fe[i].title.len, (const char *)fe[i].title.ptr);
                        f->added_by = fe[i].added_by;
                        f->paused = fe[i].paused;
                        f->last_ok_ms = fe[i].last_ok_ms;
                        f->url = malloc(fe[i].url.len + 1);
                        if (!f->url) break;
                        memcpy(f->url, fe[i].url.ptr, fe[i].url.len);
                        f->url[fe[i].url.len] = '\0';
                        e->n_feeds++;
                    }
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_DM_CONVERSION) {
            static ocw_dm_conversion dc;
            if (ocw_decode_dm_conversion(&p, &dc) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_DMCONV);
                if (e) {
                    e->channel_id = dc.channel_id;
                    e->user_id = dc.proposed_by;
                    e->body = malloc(dc.name.len + 1);
                    if (e->body) { if (dc.name.len) memcpy(e->body, dc.name.ptr, dc.name.len); e->body[dc.name.len] = '\0'; }
                    if (dc.count && (e->ids = calloc(dc.count, sizeof *e->ids)) != NULL) {
                        for (uint16_t k = 0; k < dc.count; k++) e->ids[k] = dc.agreed[k];
                        e->n_ids = dc.count;
                    }
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_CONVERSATION_CLOSED) {
            ocw_set_closed cc;
            if (ocw_decode_set_closed(&p, &cc) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_CONV_CLOSED);
                if (e) { e->channel_id = cc.channel_id; e->op = cc.closed; oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_PIN_UPDATED) {
            ocw_pin_updated pu;
            if (ocw_decode_pin_updated(&p, &pu) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_PIN);
                if (e) {
                    e->channel_id  = pu.channel_id;
                    e->message_id  = pu.message_id;
                    e->user_id     = pu.user_id;      /* the pinner */
                    e->op          = pu.op;
                    e->server_time = pu.pinned_at;
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_PINNED_MSG) {
            ocw_pinned_msg pm;
            if (ocw_decode_pinned_msg(&p, &pm) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_PINNED_MSG);
                if (e) {
                    e->channel_id  = pm.channel_id;
                    e->message_id  = pm.message_id;
                    e->author_id   = pm.author_id;
                    e->server_time = pm.server_time;
                    e->user_id     = pm.pinned_by;
                    e->pinned_at   = pm.pinned_at;
                    e->action      = pm.action;   /* REQ-058 */
                    size_t an = pm.attach_name.len < sizeof e->author_name - 1
                              ? pm.attach_name.len : sizeof e->author_name - 1;
                    memcpy(e->author_name, pm.attach_name.ptr, an);
                    e->author_name[an] = '\0';
                    e->body = malloc(pm.body.len + 1);
                    if (e->body) {
                        if (pm.body.len) memcpy(e->body, pm.body.ptr, pm.body.len);
                        e->body[pm.body.len] = '\0';
                    }
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_PINS) {
            ocw_pins pn;
            if (ocw_decode_pins(&p, &pn) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_PINS_END);
                if (e) { e->channel_id = pn.channel_id; e->count = pn.count; oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_FORWARD) {
            ocw_forward fw;
            if (ocw_decode_forward(&p, &fw) == OCW_OK) {
                /* The held message's own forward waits with it; any other
                 * releases the hold first. */
                if (ctx->holding && fw.message_id != ctx->held_id) held_release(ctx, to_ui);
                oca_queue *out = ctx->holding ? ctx->held : to_ui;
                oca_ev *e = oca_ev_new(OCA_EV_FORWARD);
                if (e) {
                    e->channel_id   = fw.channel_id;
                    e->message_id   = fw.message_id;
                    e->src_channel  = fw.src_channel;
                    e->src_message  = fw.src_message;
                    e->author_id    = fw.src_author;
                    e->src_n_attach = fw.n_attach;
                    e->action       = fw.src_action;   /* REQ-058 */
                    if (fw.src_attach_name.len < sizeof e->src_attach_name) {
                        memcpy(e->src_attach_name, fw.src_attach_name.ptr,
                               fw.src_attach_name.len);
                        e->src_attach_name[fw.src_attach_name.len] = '\0';
                    }
                    e->body = malloc(fw.src_excerpt.len + 1);
                    if (e->body) {
                        memcpy(e->body, fw.src_excerpt.ptr, fw.src_excerpt.len);
                        e->body[fw.src_excerpt.len] = '\0';
                    }
                    oca_queue_push(out, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_UNFURL) {
            ocw_unfurl uf;
            if (ocw_decode_unfurl(&p, &uf) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_UNFURL);
                if (e) {
                    e->channel_id = uf.channel_id;
                    e->message_id = uf.message_id;
                    e->body = malloc(uf.url.len + 1);
                    if (e->body) { memcpy(e->body, uf.url.ptr, uf.url.len); e->body[uf.url.len] = '\0'; }
                    e->topic = malloc(uf.title.len + 1);
                    if (e->topic) { memcpy(e->topic, uf.title.ptr, uf.title.len); e->topic[uf.title.len] = '\0'; }
                    e->preview = malloc(uf.descr.len + 1);
                    if (e->preview) { memcpy(e->preview, uf.descr.ptr, uf.descr.len); e->preview[uf.descr.len] = '\0'; }
                    if (e->body && e->topic && e->preview) oca_queue_push(to_ui, e);
                    else oca_ev_free(e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_REACTION_UPDATED) {
            ocw_reaction_updated ru;
            if (ocw_decode_reaction_updated(&p, &ru) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_REACTION);
                if (e) {
                    e->channel_id = ru.channel_id;
                    e->message_id = ru.message_id;
                    e->user_id = ru.user_id;
                    e->op = ru.op;
                    e->count = (uint32_t)ru.count;
                    size_t en = ru.emoji.len < sizeof e->emoji - 1 ? ru.emoji.len : sizeof e->emoji - 1;
                    memcpy(e->emoji, ru.emoji.ptr, en);
                    e->emoji[en] = '\0';
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_TYPING_UPDATE) {
            ocw_typing_update tu;
            if (ocw_decode_typing_update(&p, &tu) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_TYPING);
                if (e) { e->channel_id = tu.channel_id; e->user_id = tu.user_id;
                         e->parent_id = tu.thread_root;   /* the thread, 0 the main scroll (REQ-121) */
                         oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_MSG_EDITED) {
            ocw_msg_edited me;
            if (ocw_decode_msg_edited(&p, &me) == OCW_OK) {
                oca_queue *out = held_begin(ctx, to_ui, me.message_id);
                oca_ev *e = e2e_elsewhere(ctx, me.channel_id) ? NULL : oca_ev_new(OCA_EV_EDIT);
                if (e) {
                    e->channel_id = me.channel_id;
                    e->message_id = me.message_id;
                    e->body = body_for_ui(ctx, me.channel_id, me.body);
                    oca_queue_push(out, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_MSG_DELETED) {
            ocw_msg_deleted md;
            if (ocw_decode_msg_deleted(&p, &md) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_DELETE);
                if (e) { e->channel_id = md.channel_id; e->message_id = md.message_id; oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_FOUND_AT_TIME) {
            ocw_found_at_time fa;
            if (ocw_decode_found_at_time(&p, &fa) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_FOUND_AT_TIME);
                if (e) {
                    e->channel_id = fa.channel_id; e->parent_id = fa.parent_id;
                    e->message_id = fa.message_id; e->server_time = fa.server_time; e->op = fa.exact;
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_MESSAGE_MOVED) {   /* REQ-053 */
            ocw_message_moved mv;
            if (ocw_decode_message_moved(&p, &mv) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_MESSAGE_MOVED);
                if (e) {
                    e->message_id = mv.message_id; e->channel_id = mv.from_channel;
                    e->to_channel = mv.to_channel; e->parent_id = mv.to_parent; e->count = mv.count;
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_THREAD_REPLY) {
            ocw_thread_reply tr;
            if (ocw_decode_thread_reply(&p, &tr) == OCW_OK) {
                oca_queue *out = held_begin(ctx, to_ui, tr.message_id);
                oca_ev *e = e2e_elsewhere(ctx, tr.channel_id) ? NULL : oca_ev_new(OCA_EV_THREAD_REPLY);
                if (e) {
                    e->channel_id = tr.channel_id;
                    e->parent_id = tr.parent_id;
                    e->message_id = tr.message_id;
                    e->author_id = tr.author_id;
                    e->server_time = tr.server_time;
                    e->count = tr.reply_count;
                    e->participant = tr.participant;
                    e->also_channel = tr.also_channel;
                    e->broadcast_stored = tr.broadcast_stored;
                    e->msg_kind = tr.kind;       /* a call's card in a thread (REQ-304) */
                    e->call_id = tr.call_id;
                    slice_into(e->via, sizeof e->via, tr.via);
                    slice_into(e->author_name, sizeof e->author_name, tr.author_name);   /* an app's own name */
                    slice_into(e->author_icon, sizeof e->author_icon, tr.author_icon);   /* and icon */
                    e->body = body_for_ui(ctx, tr.channel_id, tr.body);
                    oca_queue_push(out, e);
                    push_attachments(out, tr.channel_id, tr.message_id, tr.attach, tr.n_attach);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_THREAD) {
            /* The replay's terminator. Decoded so the model can tell a thread's
             * HISTORY from a reply that just happened: both arrive as
             * THREAD_REPLY, and only the second one is news. */
            ocw_thread th;
            if (ocw_decode_thread(&p, &th) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_THREAD_END);
                if (e) { e->parent_id = th.parent_id; e->count = th.count; oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_THREAD_META) {
            ocw_thread_meta tm;
            if (ocw_decode_thread_meta(&p, &tm) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_THREAD_META);
                if (e) {
                    e->message_id = tm.message_id; e->count = tm.reply_count;
                    e->server_time = tm.last_reply_at;
                    e->n_repliers = tm.n_repliers;
                    memcpy(e->repliers, tm.repliers, sizeof e->repliers);
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_SEARCH_RESULTS) {
            ocw_search_result_entry se[64]; uint16_t count = 0; uint8_t trunc = 0;
            if (ocw_decode_search_results(&p, se, 64, &count, &trunc) != OCW_OK) return -1;
            /* Our own 64-entry decode cap truncates just as surely as the
             * server's does, so report either. */
            if (count > 64) { count = 64; trunc = 1; }
            for (uint16_t i = 0; i < count; i++) {
                oca_ev *e = oca_ev_new(OCA_EV_SEARCH_RESULT);
                if (!e) continue;
                e->status = (i + 1 == count) ? trunc : 0;
                e->channel_id = se[i].channel_id;
                e->message_id = se[i].message_id;
                e->author_id = se[i].author_id;
                e->server_time = se[i].server_time;
                e->action = se[i].action;   /* REQ-058 */
                e->rank = se[i].rank;
                e->body = malloc(se[i].snippet.len + 1);
                if (e->body) { memcpy(e->body, se[i].snippet.ptr, se[i].snippet.len); e->body[se[i].snippet.len] = '\0'; }
                oca_queue_push(to_ui, e);
            }
            /* A page with no rows still ends a page: one event, message_id 0,
             * so the model learns that a "load more" found nothing and stops
             * offering another. */
            if (count == 0) {
                oca_ev *e = oca_ev_new(OCA_EV_SEARCH_RESULT);
                if (e) { e->status = trunc; oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_POLL) {
            /* A poll's definition and tallies (REQ-225). It follows its
             * message's ACTION, so a held message has been released by now. */
            ocw_poll_msg pm;
            if (ocw_decode_poll(&p, &pm) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_POLL);
                if (e && (e->poll = calloc(1, sizeof *e->poll))) {
                    e->channel_id = pm.channel_id;
                    e->message_id = pm.message_id;
                    e->poll->flags = pm.flags;
                    e->poll->close_at_ms = pm.close_at_ms;
                    e->poll->voters = pm.voters;
                    e->poll->mine = pm.mine;
                    e->poll->n_options = pm.n_options;
                    for (uint8_t i = 0; i < pm.n_options; i++) {
                        size_t n = pm.options[i].label.len < OCW_POLL_OPTION_MAX ? pm.options[i].label.len : OCW_POLL_OPTION_MAX;
                        memcpy(e->poll->labels[i], pm.options[i].label.ptr, n);
                        e->poll->labels[i][n] = '\0';
                        e->poll->counts[i] = pm.options[i].count;
                    }
                    oca_queue_push(to_ui, e);
                } else {
                    oca_ev_free(e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_TODO) {
            /* A to-do list's state, one range of its tasks per frame. */
            static ocw_todo_msg tm;
            if (ocw_decode_todo(&p, &tm) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_TODO);
                oca_todo_view *v = e ? calloc(1, sizeof *v) : NULL;
                if (v) v->tasks = calloc(tm.n ? tm.n : 1, sizeof *v->tasks);
                if (e && v && v->tasks) {
                    e->todo = v;
                    e->channel_id = tm.channel_id;
                    e->message_id = tm.message_id;
                    e->todo_first = tm.first;
                    e->todo_n = tm.n;
                    v->author_id = tm.author_id;
                    v->total = tm.total;
                    v->cap = tm.n;
                    v->title = slice_text(tm.title);
                    for (uint8_t i = 0; i < tm.n; i++) {
                        v->tasks[i].name = slice_text(tm.tasks[i].name);
                        v->tasks[i].desc = slice_text(tm.tasks[i].description);
                        v->tasks[i].done = tm.tasks[i].done;
                        v->tasks[i].done_by = tm.tasks[i].done_by;
                        v->tasks[i].done_at_ms = tm.tasks[i].done_at_ms;
                    }
                    oca_queue_push(to_ui, e);
                } else {
                    if (v) { free(v->tasks); free(v); }
                    oca_ev_free(e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_POLL_VOTERS) {
            enum { VOTERS_CAP = 4096 };
            ocw_poll_voter *vs = malloc(VOTERS_CAP * sizeof *vs);
            uint16_t count = 0; uint64_t mid = 0;
            if (vs && ocw_decode_poll_voters(&p, vs, VOTERS_CAP, &count, &mid) == OCW_OK) {
                if (count > VOTERS_CAP) count = VOTERS_CAP;
                for (uint16_t i = 0; i < count; i++) {
                    oca_ev *e = oca_ev_new(OCA_EV_POLL_VOTERS);
                    if (!e) continue;
                    e->message_id = mid;
                    e->user_id = vs[i].user_id;
                    e->poll_option = vs[i].option;
                    oca_queue_push(to_ui, e);
                }
            }
            free(vs);
        } else if (hdr.msg_type == OCW_MSG_REACTIONS) {
            ocw_reaction_entry re[256]; uint16_t count = 0; uint64_t mid = 0;
            if (ocw_decode_reactions(&p, re, 256, &count, &mid) != OCW_OK) return -1;
            if (count > 256) count = 256;
            for (uint16_t i = 0; i < count; i++) {
                oca_ev *e = oca_ev_new(OCA_EV_REACTIONS);
                if (!e) continue;
                e->message_id = mid;
                e->user_id = re[i].user_id;
                size_t n = re[i].emoji.len < sizeof e->emoji - 1 ? re[i].emoji.len : sizeof e->emoji - 1;
                memcpy(e->emoji, re[i].emoji.ptr, n); e->emoji[n] = '\0';
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_NOTIFY_PREFS) {
            enum { NPREF_CAP = 256 };
            ocw_notify_pref_entry ne[NPREF_CAP]; uint16_t count = 0;
            uint8_t npdefault = 0;
            if (ocw_decode_notify_prefs(&p, ne, NPREF_CAP, &count, &npdefault) != OCW_OK) return -1;
            if (count > NPREF_CAP) count = NPREF_CAP;
            /* Header first (the sync boundary), then one event per channel. The
             * DND window left with REQ-136 — the schedule is its own frame. */
            oca_ev *h = oca_ev_new(OCA_EV_DND);
            if (h) {
                h->op = npdefault;                /* REQ-134 */
                oca_queue_push(to_ui, h);
            }
            for (uint16_t i = 0; i < count; i++) {
                oca_ev *e = oca_ev_new(OCA_EV_NOTIFY_PREF);
                if (!e) continue;
                e->channel_id = ne[i].channel_id;
                e->op = ne[i].level;
                e->status = ne[i].muted;      /* distinct from the level */
                e->participant = ne[i].follow_threads;   /* every thread followed (REQ-282) */
                e->muted_until_ms = ne[i].muted_until_ms; /* a timed mute's end (REQ-137) */
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_THREAD_SUMMARY) {
            ocw_thread_summary ts;
            if (ocw_decode_thread_summary(&p, &ts) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_THREAD_SUMMARY);
                if (e) {
                    e->message_id  = ts.root_id;
                    e->channel_id  = ts.channel_id;
                    e->author_id   = ts.root_author;
                    e->server_time = ts.root_at;
                    e->pinned_at   = ts.last_reply_at;
                    e->reply_count = ts.reply_count;
                    e->unread_count= ts.unread;
                    e->following   = ts.following;
                    e->action      = ts.action;   /* REQ-058 */
                    e->body = malloc(ts.preview.len + 1);
                    if (e->body) {
                        if (ts.preview.len) memcpy(e->body, ts.preview.ptr, ts.preview.len);
                        e->body[ts.preview.len] = '\0';
                    }
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_THREADS) {
            ocw_threads th;
            if (ocw_decode_threads(&p, &th) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_THREADS_END);
                if (e) { e->count = th.count; oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_SCHEDULE) {
            ocw_schedule sc; ocw_schedule_day days[OCW_SCHEDULE_DAYS];
            if (ocw_decode_schedule(&p, &sc, days) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_SCHEDULE);
                if (e) {
                    e->sched_mode = sc.mode;
                    e->tz_offset_min = sc.tz_offset_min;
                    e->sched_start_min = sc.start_min;
                    e->sched_end_min = sc.end_min;
                    e->n_sched_days = sc.count;
                    for (uint8_t i = 0; i < sc.count; i++) e->sched_days[i] = days[i];
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_MUTED_USERS) {
            uint64_t *ids = calloc(OCW_MAX_MUTED_USERS, sizeof *ids);
            uint16_t n = 0;
            if (!ids) return -1;
            if (ocw_decode_muted_users(&p, ids, &n) != OCW_OK) { free(ids); return -1; }
            oca_ev *e = oca_ev_new(OCA_EV_MUTED_USERS);
            if (e) { e->ids = ids; e->n_ids = n; oca_queue_push(to_ui, e); }
            else free(ids);
        } else if (hdr.msg_type == OCW_MSG_SEARCH_EXCLUDED) {
            uint64_t *ids = calloc(OCW_MAX_SEARCH_EXCLUDED, sizeof *ids);
            uint16_t n = 0;
            if (!ids) return -1;
            if (ocw_decode_search_excluded(&p, ids, &n) != OCW_OK) { free(ids); return -1; }
            oca_ev *e = oca_ev_new(OCA_EV_SEARCH_EXCLUDED);
            if (e) { e->ids = ids; e->n_ids = n; oca_queue_push(to_ui, e); }
            else free(ids);
        } else if (hdr.msg_type == OCW_MSG_INVITEE_JOINED) {
            ocw_invitee_joined ij;
            if (ocw_decode_invitee_joined(&p, &ij) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_INVITEE_JOINED);
            if (e) { e->user_id = ij.user_id; oca_queue_push(to_ui, e); }
        } else if (hdr.msg_type == OCW_MSG_SIDEBAR_SUGGESTIONS) {
            ocw_sidebar_suggestions *sg = calloc(1, sizeof *sg);
            if (!sg || ocw_decode_sidebar_suggestions(&p, sg) != OCW_OK) { free(sg); return -1; }
            oca_ev *e = oca_ev_new(OCA_EV_SIDEBAR_SUGGESTIONS);
            if (e) { e->suggest = sg; oca_queue_push(to_ui, e); }
            else free(sg);
        } else if (hdr.msg_type == OCW_MSG_FILE_ACCESS_INFO) {
            ocw_file_access_info fi;
            if (ocw_decode_file_access_info(&p, &fi) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_FILE_ACCESS);
            if (e) {
                e->message_id = fi.attachment_id;
                e->channel_id = fi.channel_id;
                e->op = fi.kind;
                e->fa_members = fi.members;
                e->body = strndup((const char *)fi.name.ptr, fi.name.len < OCW_MAX_CHANNEL_NAME ? fi.name.len : OCW_MAX_CHANNEL_NAME);
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_FILE_FOLDERS) {
            ocw_file_folder_entry fe[OCW_MAX_FOLDER_ROWS];
            uint16_t n = 0, ns = 0;
            uint64_t *star = calloc(OCW_MAX_FOLDER_FILES, sizeof *star);
            if (!star || ocw_decode_file_folders_starred(&p, fe, OCW_MAX_FOLDER_ROWS, &n, star, OCW_MAX_FOLDER_FILES, &ns) != OCW_OK) {
                free(star);
                return -1;
            }
            oca_ev *e = oca_ev_new(OCA_EV_FILE_FOLDERS);
            if (e) {
                e->folders = calloc(n ? n : 1, sizeof *e->folders);
                for (uint16_t i = 0; e->folders && i < n; i++) {
                    e->folders[i].id = fe[i].folder_id;
                    snprintf(e->folders[i].name, sizeof e->folders[i].name, "%.*s",
                             (int)(fe[i].name.len < OCW_FOLDER_NAME_MAX ? fe[i].name.len : OCW_FOLDER_NAME_MAX),
                             (const char *)fe[i].name.ptr);
                    e->folders[i].position = fe[i].position;
                    e->folders[i].count = fe[i].count;
                    e->folders[i].kind = fe[i].kind;
                }
                e->n_folders = e->folders ? n : 0;
                e->starred = star;
                e->n_starred = ns;
                oca_queue_push(to_ui, e);
            } else free(star);
        } else if (hdr.msg_type == OCW_MSG_BLOCKS) {
            uint64_t *ids = calloc(OCW_MAX_BLOCKS, sizeof *ids);
            uint16_t n = 0; uint8_t priv = 0;
            if (!ids) return -1;
            if (ocw_decode_blocks(&p, &priv, ids, &n) != OCW_OK) { free(ids); return -1; }
            oca_ev *e = oca_ev_new(OCA_EV_BLOCKS);
            if (e) { e->ids = ids; e->n_ids = n; e->status = priv; oca_queue_push(to_ui, e); }
            else free(ids);
        } else if (hdr.msg_type == OCW_MSG_BLOCK_LIST) {
            ocw_block_entry *ents = calloc(OCW_BLOCK_LIST_MAX, sizeof *ents);
            uint16_t n = 0;
            if (!ents) return -1;
            if (ocw_decode_block_list(&p, ents, &n) != OCW_OK) { free(ents); return -1; }
            uint64_t *flat = calloc((size_t)n * 3 + 1, sizeof *flat);
            oca_ev *e = flat ? oca_ev_new(OCA_EV_BLOCK_LIST) : NULL;
            if (e) {
                for (uint16_t i = 0; i < n; i++) {
                    flat[3 * i] = ents[i].blocker_id; flat[3 * i + 1] = ents[i].blocked_id; flat[3 * i + 2] = ents[i].since_ms;
                }
                e->ids = flat; e->n_ids = (size_t)n * 3;
                oca_queue_push(to_ui, e);
            } else free(flat);
            free(ents);
        } else if (hdr.msg_type == OCW_MSG_ALERT_PREFS) {
            ocw_slice terms[OCW_MAX_KEYWORDS]; uint8_t nt = 0;
            uint64_t people[OCW_MAX_PRIORITY]; uint8_t np = 0;
            if (ocw_decode_alert_prefs(&p, terms, OCW_MAX_KEYWORDS, &nt,
                                      people, OCW_MAX_PRIORITY, &np) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_ALERT_PREFS);
                if (e) {
                    for (uint8_t i = 0; i < nt; i++) {
                        size_t len = terms[i].len < OCW_KEYWORD_MAX - 1 ? terms[i].len : OCW_KEYWORD_MAX - 1;
                        if (len) memcpy(e->kw_terms[i], terms[i].ptr, len);
                        e->kw_terms[i][len] = '\0';
                    }
                    e->n_kw_terms = nt;
                    for (uint8_t i = 0; i < np; i++) e->pri_people[i] = people[i];
                    e->n_pri_people = np;
                    oca_queue_push(to_ui, e);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_READ_RECEIPTS) {
            ocw_read_receipts rr;
            if (ocw_decode_read_receipts(&p, &rr) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_READ_RECEIPTS);
                if (e) { e->status = rr.share ? 1 : 0; oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_SNOOZE) {
            ocw_snooze sn;
            if (ocw_decode_snooze(&p, &sn) == OCW_OK) {
                oca_ev *e = oca_ev_new(OCA_EV_SNOOZE);
                if (e) { e->server_time = sn.until_ms; oca_queue_push(to_ui, e); }
            }
        } else if (hdr.msg_type == OCW_MSG_GROUP_INFO) {
            /* User groups (REQ-307): one, whole -- listed or pushed on a change. */
            oca_ev *e = oca_ev_new(OCA_EV_GROUP);
            oca_group_view *g = e ? calloc(1, sizeof *g) : NULL;
            if (!e || !g) { oca_ev_free(e); free(g); return 0; }
            ocw_group_info gi;
            if (ocw_decode_group_info(&p, &gi, g->members, OCW_MAX_GROUP_MEMBERS) != OCW_OK) {
                oca_ev_free(e); free(g); return -1;
            }
            g->id = gi.group_id; g->created_by = gi.created_by; g->n_members = gi.count;
            snprintf(g->handle, sizeof g->handle, "%.*s", (int)gi.handle.len, (const char *)gi.handle.ptr);
            snprintf(g->name, sizeof g->name, "%.*s", (int)gi.name.len, (const char *)gi.name.ptr);
            snprintf(g->description, sizeof g->description, "%.*s", (int)gi.description.len,
                     (const char *)gi.description.ptr);
            e->group = g;
            e->message_id = g->id;
            oca_queue_push(to_ui, e);
        } else if (hdr.msg_type == OCW_MSG_GROUP_DELETED) {
            ocw_group_ref gr;
            if (ocw_decode_group_ref(&p, &gr) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_GROUP_DELETED);
            if (e) { e->message_id = gr.group_id; oca_queue_push(to_ui, e); }
        } else if (hdr.msg_type == OCW_MSG_GROUPS_END) {
            ocw_groups_end ge;
            if (ocw_decode_groups_end(&p, &ge) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_GROUPS_END);
            if (e) { e->count = ge.count; oca_queue_push(to_ui, e); }
        } else if (hdr.msg_type == OCW_MSG_CHANNEL_GROUPS) {
            oca_ev *e = oca_ev_new(OCA_EV_CHANNEL_GROUPS);
            if (!e) return 0;
            ocw_channel_groups cg;
            if (ocw_decode_channel_groups(&p, &cg, e->groups, OCW_MAX_CHANNEL_GROUPS) != OCW_OK) {
                oca_ev_free(e); return -1;
            }
            e->channel_id = cg.channel_id;
            e->n_groups = cg.count;
            oca_queue_push(to_ui, e);
        } else if (hdr.msg_type == OCW_MSG_CHANNEL_VIA_GROUP) {
            oca_ev *e = oca_ev_new(OCA_EV_CHANNEL_VIA_GROUP);
            uint64_t *ids = e ? calloc(OCW_MAX_MEMBER_LIST, sizeof *ids) : NULL;
            if (!e || !ids) { oca_ev_free(e); free(ids); return 0; }
            ocw_channel_via_group cv;
            if (ocw_decode_channel_via_group(&p, &cv, ids, OCW_MAX_MEMBER_LIST) != OCW_OK) {
                oca_ev_free(e); free(ids); return -1;
            }
            e->channel_id = cv.channel_id;
            e->ids = ids;
            e->n_ids = cv.count;
            oca_queue_push(to_ui, e);
        } else if (hdr.msg_type == OCW_MSG_MENTION_UNRESOLVED_MORE) {
            ocw_mention_unresolved_more um;
            if (ocw_decode_mention_unresolved_more(&p, &um) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_MENTION_UNRESOLVED_MORE);
            if (e) { e->channel_id = um.channel_id; e->message_id = um.message_id; e->count = um.total;
                     oca_queue_push(to_ui, e); }
        } else if (hdr.msg_type == OCW_MSG_EMOJI_LIST) {
            /* Static: with each entry's old names it is ~90 KB, too much for a
             * thread's stack. Only the net thread decodes here. */
            static ocw_emoji_entry ee[OCW_MAX_CUSTOM_EMOJI]; uint16_t count = 0;
            if (ocw_decode_emoji_list(&p, ee, OCW_MAX_CUSTOM_EMOJI, &count) != OCW_OK) return -1;
            if (count > OCW_MAX_CUSTOM_EMOJI) count = OCW_MAX_CUSTOM_EMOJI;
            oca_ev *b = oca_ev_new(OCA_EV_EMOJI_BEGIN);
            if (b) oca_queue_push(to_ui, b);
            for (uint16_t i = 0; i < count; i++) {
                oca_ev *e = oca_ev_new(OCA_EV_EMOJI);
                if (!e) continue;
                e->message_id = ee[i].attachment_id;
                e->user_id = ee[i].created_by;
                e->body = malloc(ee[i].name.len + 1);
                if (e->body) { memcpy(e->body, ee[i].name.ptr, ee[i].name.len); e->body[ee[i].name.len] = '\0'; }
                e->created_at = ee[i].created_at;
                /* Its old names, space-separated (a name holds no space). */
                if (ee[i].n_aliases) {
                    size_t need = 1;
                    for (uint8_t k = 0; k < ee[i].n_aliases; k++) need += ee[i].aliases[k].len + 1;
                    if ((e->topic = malloc(need)) != NULL) {
                        size_t at = 0;
                        for (uint8_t k = 0; k < ee[i].n_aliases; k++) {
                            if (at) e->topic[at++] = ' ';
                            memcpy(e->topic + at, ee[i].aliases[k].ptr, ee[i].aliases[k].len);
                            at += ee[i].aliases[k].len;
                        }
                        e->topic[at] = '\0';
                    }
                }
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_PROFILE_FIELDS) {
            ocw_profile_field pf[OCW_MAX_PROFILE_FIELDS]; uint8_t count = 0;
            if (ocw_decode_profile_fields(&p, pf, &count) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_PROFILE_FIELDS);
            if (e) {
                if (count && (e->pfs = calloc(count, sizeof *e->pfs)) != NULL) {
                    for (uint8_t i = 0; i < count; i++) {
                        e->pfs[i].id = pf[i].field_id;
                        e->pfs[i].kind = pf[i].kind;
                        e->pfs[i].position = pf[i].position;
                        snprintf(e->pfs[i].text, sizeof e->pfs[i].text, "%.*s",
                                 (int)pf[i].label.len, (const char *)pf[i].label.ptr);
                        snprintf(e->pfs[i].section, sizeof e->pfs[i].section, "%.*s",
                                 (int)pf[i].section.len, (const char *)pf[i].section.ptr);
                    }
                    e->n_pfs = count;
                }
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_CLIENT_SETTINGS) {
            enum { CS_CAP = OCW_MAX_CLIENT_SETTINGS };
            ocw_client_setting_entry ce[CS_CAP];
            ocw_client_settings cst;
            if (ocw_decode_client_settings(&p, &cst, ce, CS_CAP) != OCW_OK) return -1;
            /* Only fold a bucket meant for this frontend; the daemon fans the sync
             * to all of a user's connections regardless of client_type. */
            const char *ct = ctx->client_type ? ctx->client_type : "";
            if (cst.client_type.len != strlen(ct) ||
                (cst.client_type.len && memcmp(cst.client_type.ptr, ct, cst.client_type.len) != 0))
                continue;
            /* The entries are made first, so the BEGIN that clears the bucket
             * can say how many follow it: the UI thread drains its queue while
             * this one pushes, and may see BEGIN before the entries. */
            oca_ev *es[CS_CAP];
            uint16_t ne = 0;
            for (uint16_t i = 0; i < cst.count && i < CS_CAP; i++) {
                oca_ev *e = oca_ev_new(OCA_EV_SETTING);
                if (!e) continue;
                size_t kn = ce[i].key.len < sizeof e->author_name - 1 ? ce[i].key.len : sizeof e->author_name - 1;
                memcpy(e->author_name, ce[i].key.ptr, kn); e->author_name[kn] = '\0';
                e->body = malloc(ce[i].value.len + 1);
                if (e->body) { memcpy(e->body, ce[i].value.ptr, ce[i].value.len); e->body[ce[i].value.len] = '\0'; }
                es[ne++] = e;
            }
            oca_ev *h = oca_ev_new(OCA_EV_SETTINGS_BEGIN);   /* clears the bucket (sync boundary) */
            if (h) { h->n_settings = ne; oca_queue_push(to_ui, h); }
            for (uint16_t i = 0; i < ne; i++) oca_queue_push(to_ui, es[i]);
        } else if (hdr.msg_type == OCW_MSG_AUDIT_PAGE) {
            ocw_audit_entry ents[OCW_AUDIT_PAGE_MAX];
            uint16_t n = 0;
            if (ocw_decode_audit_page(&p, ents, OCW_AUDIT_PAGE_MAX, &n) != OCW_OK) return -1;
            oca_ev *b = oca_ev_new(OCA_EV_AUDIT_BEGIN);
            if (b) oca_queue_push(ctx->to_ui, b);
            for (uint16_t i = 0; i < n; i++) {
                oca_ev *e = oca_ev_new(OCA_EV_AUDIT);
                if (!e) break;
                e->audit.at_ms     = ents[i].at_ms;
                e->audit.actor_id  = ents[i].actor_id;
                e->audit.target_id = ents[i].target_id;
                e->audit.family    = ents[i].family;
                e->audit.outcome   = ents[i].outcome;
                e->audit.channel_id = ents[i].channel_id;
                slice_to_buf(ents[i].actor_name, e->audit.actor_name, sizeof e->audit.actor_name);
                slice_to_buf(ents[i].action,     e->audit.action,     sizeof e->audit.action);
                slice_to_buf(ents[i].target,     e->audit.target,     sizeof e->audit.target);
                slice_to_buf(ents[i].detail,     e->audit.detail,     sizeof e->audit.detail);
                oca_queue_push(ctx->to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_ALERTS_SUMMARY) {
            ocw_alerts_summary sm;
            if (ocw_decode_alerts_summary(&p, &sm) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_SRVALERTS);
            if (e) { e->count = sm.unacked; e->srvalert_current = sm.current; oca_queue_push(ctx->to_ui, e); }
        } else if (hdr.msg_type == OCW_MSG_ALERTS) {
            static ocw_alert rows[OCW_MAX_ALERTS];
            ocw_alerts al;
            if (ocw_decode_alerts(&p, &al, rows, OCW_MAX_ALERTS) != OCW_OK) return -1;
            oca_ev *b = oca_ev_new(OCA_EV_SRVALERT_BEGIN);
            if (b) oca_queue_push(ctx->to_ui, b);
            for (uint16_t i = 0; i < al.count; i++) {
                oca_ev *e = oca_ev_new(OCA_EV_SRVALERT);
                if (!e) break;
                if (!(e->srvalert = calloc(1, sizeof *e->srvalert))) { oca_ev_free(e); break; }
                oca_srvalert_view *v = e->srvalert;
                v->id = rows[i].id; v->first_ms = rows[i].first_ms; v->last_ms = rows[i].last_ms;
                v->count = rows[i].count; v->current = rows[i].current; v->acked = rows[i].acked;
                slice_to_buf(rows[i].key, v->key, sizeof v->key);
                slice_to_buf(rows[i].message, v->message, sizeof v->message);
                oca_queue_push(ctx->to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_USAGE) {
            static __thread ocw_usage_day days[OCW_USAGE_MAX_DAYS];
            static __thread ocw_usage_week weeks[OCW_USAGE_MAX_WEEKS];
            static __thread ocw_usage_channel chans[OCW_USAGE_TOP_CHANNELS];
            ocw_usage us;
            if (ocw_decode_usage(&p, &us, days, weeks, chans) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_USAGE);
            oca_usage_view *v = e ? calloc(1, sizeof *v) : NULL;
            if (e && v) {
                v->days = us.days; v->n_days = us.n_days; v->n_weeks = us.n_weeks; v->n_channels = us.n_channels;
                v->heavy_budget_mb = us.heavy_budget_mb; v->heavy_held_mb = us.heavy_held_mb;
                memcpy(v->heavy_waiting, us.heavy_waiting, sizeof v->heavy_waiting);
                memcpy(v->day, us.day, (size_t)us.n_days * sizeof *v->day);
                memcpy(v->week, us.week, (size_t)us.n_weeks * sizeof *v->week);
                for (uint16_t i = 0; i < us.n_channels; i++) {
                    v->channel[i].id = us.channel[i].channel_id;
                    v->channel[i].messages = us.channel[i].messages;
                    v->channel[i].is_private = us.channel[i].is_private;
                    slice_to_buf(us.channel[i].name, v->channel[i].name, sizeof v->channel[i].name);
                }
                e->usage = v;
                oca_queue_push(ctx->to_ui, e);
            } else {
                free(v);
                if (e) oca_ev_free(e);
            }
        } else if (hdr.msg_type == OCW_MSG_HEAVY_QUEUED) {
            ocw_heavy_queued hq;
            if (ocw_decode_heavy_queued(&p, &hq) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_HEAVY_QUEUED);
            if (e) { e->status = hq.kind; e->message_id = hq.id; oca_queue_push(ctx->to_ui, e); }
        } else if (hdr.msg_type == OCW_MSG_STORAGE_STATUS) {
            ocw_storage_status ss;
            if (ocw_decode_storage_status(&p, &ss) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_STORAGE);
            if (e) {
                e->storage.total_bytes  = ss.total_bytes;
                e->storage.avail_bytes  = ss.avail_bytes;
                e->storage.attach_bytes = ss.attach_bytes;
                e->storage.attach_count = ss.attach_count;
                e->storage.rec_orphan   = ss.reclaimed_orphan;
                e->storage.rec_expired  = ss.reclaimed_expired;
                e->storage.rec_evicted  = ss.reclaimed_evicted;
                e->storage.last_reclaim_ms = ss.last_reclaim_ms;
                e->storage.max_age_days = ss.max_age_days;
                e->storage.reserve_bytes = ss.reserve_bytes;
                e->storage.evict_enabled = ss.evict_enabled;
                e->storage.under_pressure = ss.under_pressure;
                oca_queue_push(ctx->to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_READ_CURSOR) {
            ocw_read_cursor rc;
            if (ocw_decode_read_cursor(&p, &rc) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_READ_CURSOR);
            if (e) { e->channel_id = rc.channel_id; e->user_id = rc.user_id; e->message_id = rc.message_id; oca_queue_push(to_ui, e); }
        } else if (hdr.msg_type == OCW_MSG_PROFILE_UPDATED) {
            ocw_profile_updated pu;
            if (ocw_decode_profile_updated(&p, &pu) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_PROFILE);
            if (e) {
                e->user_id = pu.user_id;
                e->body = malloc(pu.display_name.len + 1);
                if (e->body) { memcpy(e->body, pu.display_name.ptr, pu.display_name.len); e->body[pu.display_name.len] = '\0'; }
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_USER_UPDATED) {
            ocw_user_updated uu;
            if (ocw_decode_user_updated(&p, &uu) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_USER_UPDATED);
            if (e) { e->user_id = uu.user_id; e->status = uu.role; e->op = uu.disabled; oca_queue_push(to_ui, e); }
        } else if (hdr.msg_type == OCW_MSG_CREDENTIAL_RESET) {
            ocw_credential_reset cr;
            if (ocw_decode_credential_reset(&p, &cr) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_CREDENTIAL_RESET);
            if (e) {
                e->user_id = cr.user_id;
                e->body = malloc(cr.token.len + 1);
                if (e->body) { memcpy(e->body, cr.token.ptr, cr.token.len); e->body[cr.token.len] = '\0'; }
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_INVITE_CREATED) {
            ocw_invite_created ic;
            if (ocw_decode_invite_created(&p, &ic) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_INVITE);
            if (e) {
                e->op = ic.role;
                e->server_time = ic.expires_at;
                e->uses = ic.uses;
                e->body = malloc(ic.token.len + 1);
                if (e->body) { memcpy(e->body, ic.token.ptr, ic.token.len); e->body[ic.token.len] = '\0'; }
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_UPLOAD_READY) {
            ocw_upload_ready rd;
            if (ocw_decode_upload_ready(&p, &rd) == OCW_OK && ctx && ctx->xfer->mode == 1) {
                xfer_entry *x = ctx->xfer;
                x->id = rd.attachment_id;
                x->chunk = rd.chunk_size ? rd.chunk_size : OCW_ATTACH_CHUNK_SIZE;
                if (x->chunk > OCW_ATTACH_CHUNK_SIZE) x->chunk = OCW_ATTACH_CHUNK_SIZE;
                x->win_chunks = rd.window_bytes / x->chunk;
                if (x->win_chunks == 0) x->win_chunks = 1;
                upload_pump(ctx);
            }
        } else if (hdr.msg_type == OCW_MSG_UPLOAD_ACK) {
            ocw_upload_ack ack;
            if (ocw_decode_upload_ack(&p, &ack) == OCW_OK && ctx && ctx->xfer->mode == 1 &&
                ack.attachment_id == ctx->xfer->id) {
                ctx->xfer->acked_seq = ack.acked_through;
                upload_pump(ctx);
            }
        } else if (hdr.msg_type == OCW_MSG_UPLOAD_OK) {
            ocw_upload_ok ok;
            if (ocw_decode_upload_ok(&p, &ok) == OCW_OK && ctx && ctx->xfer->mode == 1 &&
                ok.attachment_id == ctx->xfer->id) {
                xfer_entry *x = ctx->xfer;
                if (x->purpose == 3) {
                    /* A video message (REQ-162): poster, then video, then its media
                     * facts. The job stays busy across the steps, so nothing else
                     * starts between them. */
                    xqueue *q = ctx->xq;
                    oca_cmd *job = q->active;
                    if (q->vstage == 0) {
                        q->vposter = x->id;
                        xfer_reset(x);
                        q->vstage = 1;
                        char vname[128];
                        snprintf(vname, sizeof vname, "%s.mp4", job->body2 ? job->body2 : "video-message");
                        begin_upload(ctx, job->channel_id, vname, "video/mp4",
                                     job->blob, job->blob_len, 3, NULL);
                    } else if (q->vstage == 1 && job->body3 && job->body3[0]) {
                        /* Its transcript next (VIDEO-MESSAGES.md §10b), as a text file. */
                        q->vvideo = x->id;
                        xfer_reset(x);
                        q->vstage = 3;
                        char tname[128];
                        snprintf(tname, sizeof tname, "%s.txt", job->body2 ? job->body2 : "video-message");
                        begin_upload(ctx, job->channel_id, tname, "text/plain",
                                     (const uint8_t *)job->body3, strlen(job->body3), 3, NULL);
                    } else {
                        if (q->vstage == 3) q->vtranscript = x->id; else q->vvideo = x->id;
                        xfer_reset(x);
                        static uint8_t mf[OCW_MAX_FRAME_SIZE];
                        ocw_wbuf mw; ocw_wbuf_init(&mw, mf, sizeof mf);
                        ocw_attach_media_set ms; memset(&ms, 0, sizeof ms);
                        ms.attachment_id = q->vvideo; ms.media_kind = OCW_MEDIA_VIDEO_MESSAGE;
                        ms.duration_ms = job->duration_ms;
                        ms.width = job->media_w; ms.height = job->media_h; ms.poster_id = q->vposter;
                        if (q->vtranscript) { ms.transcript_id = q->vtranscript; ms.transcript = ocw_slice_str(job->body3); }
                        if (ocw_encode_attach_media_set(&mw, OCW_PROTOCOL_VERSION, &ms) == OCW_OK &&
                            xfer_write(ctx, mf, mw.len) == 0) {
                            x->mode = 3;
                            x->id = q->vvideo;
                            q->vstage = 2;
                        } else {
                            xfer_notice(ctx, 2, "video message: could not send");
                        }
                    }
                    continue;
                }
                if (x->purpose == 6) {
                    /* An audio clip is up: mark it one; ATTACH_MEDIA_OK posts it. */
                    xqueue *q = ctx->xq;
                    oca_cmd *job = q->active;
                    q->vvideo = x->id;
                    xfer_reset(x);
                    uint8_t af[32]; ocw_wbuf aw; ocw_wbuf_init(&aw, af, sizeof af);
                    ocw_attach_media_set ms; memset(&ms, 0, sizeof ms);
                    ms.attachment_id = q->vvideo; ms.media_kind = OCW_MEDIA_AUDIO_CLIP; ms.duration_ms = job->duration_ms;
                    if (ocw_encode_attach_media_set(&aw, OCW_PROTOCOL_VERSION, &ms) == OCW_OK &&
                        xfer_write(ctx, af, aw.len) == 0) {
                        x->mode = 3;
                        x->id = q->vvideo;
                        q->vstage = 2;
                    } else {
                        xfer_notice(ctx, 2, "audio clip: could not send");
                    }
                    continue;
                }
                if (x->purpose == 5) {
                    /* A snippet's text is up: mark it one, with its first bytes
                     * for search; ATTACH_MEDIA_OK posts it as for a video. */
                    xqueue *q = ctx->xq;
                    oca_cmd *job = q->active;
                    q->vvideo = x->id;
                    xfer_reset(x);
                    static uint8_t sf[OCW_MAX_FRAME_SIZE];
                    ocw_wbuf sw; ocw_wbuf_init(&sw, sf, sizeof sf);
                    ocw_attach_media_set ms; memset(&ms, 0, sizeof ms);
                    ms.attachment_id = q->vvideo;
                    ms.media_kind = OCW_MEDIA_SNIPPET;
                    ms.title = ocw_slice_str(job->body2 ? job->body2 : "");
                    ms.language = ocw_slice_str(job->body3 ? job->body3 : "");
                    ms.text.ptr = job->blob;
                    ms.text.len = job->blob_len < OCW_SNIPPET_INDEX_MAX ? job->blob_len : OCW_SNIPPET_INDEX_MAX;
                    /* Not cut inside a character. */
                    while (ms.text.len < job->blob_len && ms.text.len > 0 &&
                           (job->blob[ms.text.len] & 0xC0) == 0x80) ms.text.len--;
                    if (ocw_encode_attach_media_set(&sw, OCW_PROTOCOL_VERSION, &ms) == OCW_OK &&
                        xfer_write(ctx, sf, sw.len) == 0) {
                        x->mode = 3;
                        x->id = q->vvideo;
                        q->vstage = 2;
                    } else {
                        xfer_notice(ctx, 2, "snippet: could not send");
                    }
                    continue;
                }
                if (x->purpose == 4) {
                    /* One of several files for one message: the next file, or,
                     * after the last, the message carrying them all. */
                    xqueue *q = ctx->xq;
                    oca_cmd *job = q->active;
                    q->fids[q->ffile] = x->id;
                    if (q->ffile + 1 < job->n_paths) {
                        xfer_reset(x);
                        q->ffile++;
                        files_next(ctx);
                        continue;
                    }
                    static uint8_t pf[OCW_MAX_FRAME_SIZE];
                    ocw_wbuf pw; ocw_wbuf_init(&pw, pf, sizeof pf);
                    ocw_result pr;
                    if (job->message_id) {
                        ocw_send_reply sr; memset(&sr, 0, sizeof sr);
                        sr.channel_id = job->channel_id; sr.parent_id = job->message_id;
                        sr.also_channel = job->also_channel;
                        memcpy(sr.idem, job->idem, sizeof sr.idem);
                        sr.body = ocw_slice_str(job->body ? job->body : "");
                        sr.n_attach = job->n_paths;
                        memcpy(sr.attach_ids, q->fids, job->n_paths * sizeof q->fids[0]);
                        pr = ocw_encode_send_reply(&pw, OCW_PROTOCOL_VERSION, &sr);
                    } else {
                        ocw_send sd; memset(&sd, 0, sizeof sd);
                        sd.channel_id = job->channel_id;
                        memcpy(sd.idem, job->idem, sizeof sd.idem);
                        sd.body = ocw_slice_str(job->body ? job->body : "");
                        sd.n_attach = job->n_paths;
                        memcpy(sd.attach_ids, q->fids, job->n_paths * sizeof q->fids[0]);
                        pr = ocw_encode_send(&pw, OCW_PROTOCOL_VERSION, &sd);
                    }
                    if (pr == OCW_OK && xfer_write(ctx, pf, pw.len) == 0) post_written(ctx, x->id, x->total);
                    else xfer_notice(ctx, 2, "files: could not send the message");
                    xfer_reset(x);
                    continue;
                }
                if (x->purpose == 2) {
                    /* A custom emoji (REQ-072): claim the finished upload by name,
                     * and post nothing — the same shape as an avatar. */
                    uint8_t ef[128]; ocw_wbuf ew; ocw_wbuf_init(&ew, ef, sizeof ef);
                    ocw_add_emoji ae = { ocw_slice_str(x->ename), x->id };
                    if (ocw_encode_add_emoji(&ew, OCW_PROTOCOL_VERSION, &ae) == OCW_OK)
                        (void)xfer_write(ctx, ef, ew.len);
                    xfer_notice(ctx, 1, "emoji added");
                    xfer_reset(x);
                    continue;
                }
                if (x->purpose == 1) {
                    /* An avatar: claim it with SET_AVATAR instead of posting
                     * it. The daemon checks that the uploader is the setter, and its
                     * reclaim sweep excludes avatars — an attachment no message
                     * references would otherwise be collected as an orphan. */
                    uint8_t af[24]; ocw_wbuf aw; ocw_wbuf_init(&aw, af, sizeof af);
                    ocw_set_avatar sa = { x->id };
                    if (ocw_encode_set_avatar(&aw, OCW_PROTOCOL_VERSION, &sa) == OCW_OK)
                        (void)xfer_write(ctx, af, aw.len);
                    xfer_notice(ctx, 1, "photo updated");
                    xfer_reset(x);
                    continue;
                }
                /* Publish the pending attachment by linking it into a SEND. */
                uint8_t frame[256]; ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
                ocw_send s; memset(&s, 0, sizeof s);
                s.channel_id = x->channel;
                memcpy(s.idem, ctx->xq->active->idem, sizeof s.idem);
                s.body = ocw_slice_str("");
                s.n_attach = 1; s.attach_ids[0] = x->id;
                if (ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK && xfer_write(ctx, frame, w.len) == 0)
                    post_written(ctx, x->id, ok.size);
                xfer_reset(x);
            }
        } else if (hdr.msg_type == OCW_MSG_SNIPPET_EDITED) {
            ocw_snippet_edited se;
            if (ocw_decode_snippet_edited(&p, &se) == OCW_OK)
                push_attachments_as(to_ui, se.channel_id, se.message_id, &se.entry, 1, OCA_EV_SNIPPET_EDITED, se.attachment_id);
        } else if (hdr.msg_type == OCW_MSG_ATTACH_MEDIA_OK) {
            ocw_attach_media_ok mo;
            if (ocw_decode_attach_media_ok(&p, &mo) == OCW_OK && ctx && ctx->xfer->mode == 3 &&
                ctx->xq->active && mo.attachment_id == ctx->xq->vvideo) {
                oca_cmd *job = ctx->xq->active;
                static uint8_t frame[OCW_MAX_FRAME_SIZE];
                ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
                ocw_result er;
                if (job->edit_message_id) {
                    /* An edit (REQ-226): the new text put in the old one's place. */
                    ocw_edit_snippet es = { job->edit_message_id, job->edit_attachment_id, mo.attachment_id };
                    er = ocw_encode_edit_snippet(&w, OCW_PROTOCOL_VERSION, &es);
                } else if (job->message_id) {
                    ocw_send_reply sr; memset(&sr, 0, sizeof sr);
                    sr.channel_id = job->channel_id; sr.parent_id = job->message_id;
                    sr.also_channel = job->also_channel;
                    memcpy(sr.idem, job->idem, sizeof sr.idem);
                    sr.body = ocw_slice_str(job->body ? job->body : "");
                    sr.n_attach = 1; sr.attach_ids[0] = mo.attachment_id;
                    er = ocw_encode_send_reply(&w, OCW_PROTOCOL_VERSION, &sr);
                } else {
                    ocw_send sd; memset(&sd, 0, sizeof sd);
                    sd.channel_id = job->channel_id;
                    memcpy(sd.idem, job->idem, sizeof sd.idem);
                    sd.body = ocw_slice_str(job->body ? job->body : "");
                    sd.n_attach = 1; sd.attach_ids[0] = mo.attachment_id;
                    er = ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &sd);
                }
                if (er == OCW_OK && xfer_write(ctx, frame, w.len) == 0) {
                    if (job->edit_message_id) xfer_notice(ctx, 1, "snippet edited");
                    else post_written(ctx, mo.attachment_id, job->blob_len);
                } else {
                    xfer_notice(ctx, 2, job->type == OCA_CMD_POST_SNIPPET ? "snippet: could not send"
                                        : job->type == OCA_CMD_POST_AUDIO_CLIP ? "audio clip: could not send"
                                        : "video message: could not send");
                }
                xfer_reset(ctx->xfer);
            }
        } else if (hdr.msg_type == OCW_MSG_DOWNLOAD_INFO) {
            ocw_download_info di;
            if (ocw_decode_download_info(&p, &di) == OCW_OK && ctx && ctx->xfer->mode == 2 &&
                di.attachment_id == ctx->xfer->id) {
                ctx->xfer->total = di.total_size;
            }
        } else if (hdr.msg_type == OCW_MSG_DOWNLOAD_CHUNK) {
            ocw_download_chunk dc;
            if (ocw_decode_download_chunk(&p, &dc) == OCW_OK && ctx && ctx->xfer->mode == 2 &&
                dc.attachment_id == ctx->xfer->id && dc.seq == ctx->xfer->next_seq) {
                xfer_entry *x = ctx->xfer;
                int failed = 0;
                if (dc.data.len) {
                    if (x->fp) {
                        failed = fwrite(dc.data.ptr, 1, dc.data.len, x->fp) != dc.data.len;
                    } else {
                        /* Bounded: an image we are about to decode, not a file. */
                        if (x->buf_len + dc.data.len > (x->buf_max ? x->buf_max : INLINE_MAX)) failed = 1;
                        else {
                            if (x->buf_len + dc.data.len > x->buf_cap) {
                                size_t want = x->buf_cap ? x->buf_cap * 2 : 65536;
                                while (want < x->buf_len + dc.data.len) want *= 2;
                                uint8_t *g = realloc(x->buf, want);
                                if (!g) failed = 1; else { x->buf = g; x->buf_cap = want; }
                            }
                            if (!failed) {
                                memcpy(x->buf + x->buf_len, dc.data.ptr, dc.data.len);
                                x->buf_len += dc.data.len;
                            }
                        }
                    }
                }
                if (failed) { xfer_notice(ctx, 2, "download: write error"); xfer_reset(x); }
                else { x->done += dc.data.len; x->next_seq++; xfer_progress(ctx); }
            }
        } else if (hdr.msg_type == OCW_MSG_DOWNLOAD_END) {
            ocw_download_end de;
            if (ocw_decode_download_end(&p, &de) == OCW_OK && ctx && ctx->xfer->mode == 2 &&
                de.attachment_id == ctx->xfer->id) {
                xfer_entry *x = ctx->xfer;
                int short_read = (x->total && x->done != x->total);
                if (!x->fp) {
                    /* In-memory: hand the bytes to the UI thread, which owns them
                     * from here. No notice — an inline thumbnail is not an event
                     * the user asked for and should not toast. */
                    mem_deliver(ctx);
                } else {
                    char msg[256];
                    if (short_read)
                        snprintf(msg, sizeof msg, "download: size mismatch (%llu/%llu)",
                                 (unsigned long long)x->done, (unsigned long long)x->total);
                    else
                        snprintf(msg, sizeof msg, "saved %s (%llu bytes)", x->name, (unsigned long long)x->done);
                    xfer_notice(ctx, short_read ? 2 : 1, msg);
                    xfer_reset(x);
                }
            }
        } else if (hdr.msg_type == OCW_MSG_PREVIEW_INFO) {
            ocw_preview_info pi;
            if (ocw_decode_preview_info(&p, &pi) == OCW_OK && ctx && ctx->xfer->mode == 7 &&
                pi.attachment_id == ctx->xfer->id && pi.rung == ctx->xfer->rung)
                ctx->xfer->total = pi.total_size;
        } else if (hdr.msg_type == OCW_MSG_PREVIEW_PAGE_INFO) {
            ocw_preview_page_info pi;
            if (ocw_decode_preview_page_info(&p, &pi) == OCW_OK && ctx && ctx->xfer->mode == 7 &&
                pi.attachment_id == ctx->xfer->id && ctx->xfer->rung == OCW_PREVIEW_RUNG_PAGE_WIRE && pi.page == ctx->xfer->page) {
                ctx->xfer->total = pi.total_size;
                ctx->xfer->pages = pi.pages;
            }
        } else if (hdr.msg_type == OCW_MSG_PREVIEW_CHUNK) {
            ocw_preview_chunk pc;
            if (ocw_decode_preview_chunk(&p, &pc) == OCW_OK && ctx && ctx->xfer->mode == 7 &&
                pc.attachment_id == ctx->xfer->id && pc.rung == ctx->xfer->rung && pc.seq == ctx->xfer->next_seq) {
                xfer_entry *x = ctx->xfer;
                if (pc.data.len && mem_append(x, pc.data.ptr, pc.data.len) != 0) xfer_reset(x);
                else { x->done += pc.data.len; x->next_seq++; }
            }
        } else if (hdr.msg_type == OCW_MSG_PREVIEW_END) {
            ocw_preview_end pe;
            if (ocw_decode_preview_end(&p, &pe) == OCW_OK && ctx && ctx->xfer->mode == 7 &&
                pe.attachment_id == ctx->xfer->id && pe.rung == ctx->xfer->rung)
                mem_deliver(ctx);
        } else if (hdr.msg_type == OCW_MSG_EXPORT_INFO) {
            ocw_export_info ei;
            if (ocw_decode_export_info(&p, &ei) == OCW_OK && ctx && ctx->xfer->mode == 6 &&
                ei.attachment_id == ctx->xfer->id)
                ctx->xfer->total = ei.total_size;
        } else if (hdr.msg_type == OCW_MSG_EXPORT_CHUNK) {
            ocw_export_chunk ec;
            if (ocw_decode_export_chunk(&p, &ec) == OCW_OK && ctx && ctx->xfer->mode == 6 &&
                ec.attachment_id == ctx->xfer->id && ec.seq == ctx->xfer->next_seq) {
                xfer_entry *x = ctx->xfer;
                if (ec.data.len && fwrite(ec.data.ptr, 1, ec.data.len, x->fp) != ec.data.len) {
                    xfer_notice(ctx, 2, "export: write error");
                    xfer_reset(x);
                } else { x->done += ec.data.len; x->next_seq++; xfer_progress(ctx); }
            }
        } else if (hdr.msg_type == OCW_MSG_EXPORT_END) {
            ocw_export_end ee;
            if (ocw_decode_export_end(&p, &ee) == OCW_OK && ctx && ctx->xfer->mode == 6 &&
                ee.attachment_id == ctx->xfer->id) {
                xfer_entry *x = ctx->xfer;
                int whole = !x->total || x->done == x->total;
                int closed = x->fp && fclose(x->fp) == 0;
                x->fp = NULL;
                char msg[256];
                if (whole && closed) {
                    free(x->path);              /* kept: it arrived whole */
                    x->path = NULL;
                    snprintf(msg, sizeof msg, "saved %s (%llu bytes)", x->name, (unsigned long long)x->done);
                } else {
                    snprintf(msg, sizeof msg, "export: size mismatch (%llu/%llu)",
                             (unsigned long long)x->done, (unsigned long long)x->total);
                }
                xfer_notice(ctx, whole && closed ? 1 : 2, msg);
                xfer_reset(x);
            }
        } else if (hdr.msg_type == OCW_MSG_AUDIO_INFO) {
            ocw_audio_info ai;
            if (ocw_decode_audio_info(&p, &ai) == OCW_OK && ctx && (ctx->xfer->mode == 4 || ctx->xfer->mode == 5) &&
                ai.message_id == ctx->xfer->id)
                ctx->xfer->total = ai.total_size;
        } else if (hdr.msg_type == OCW_MSG_AUDIO_CHUNK) {
            ocw_audio_chunk ac;
            if (ocw_decode_audio_chunk(&p, &ac) == OCW_OK && ctx && (ctx->xfer->mode == 4 || ctx->xfer->mode == 5) &&
                ac.message_id == ctx->xfer->id && ac.seq == ctx->xfer->next_seq) {
                xfer_entry *x = ctx->xfer;
                int failed = 0;
                if (ac.data.len) {
                    if (x->buf_len + ac.data.len > x->buf_max) failed = 1;
                    else {
                        if (x->buf_len + ac.data.len > x->buf_cap) {
                            size_t want = x->buf_cap ? x->buf_cap * 2 : 65536;
                            while (want < x->buf_len + ac.data.len) want *= 2;
                            uint8_t *g = realloc(x->buf, want);
                            if (!g) failed = 1; else { x->buf = g; x->buf_cap = want; }
                        }
                        if (!failed) {
                            memcpy(x->buf + x->buf_len, ac.data.ptr, ac.data.len);
                            x->buf_len += ac.data.len;
                        }
                    }
                }
                if (failed) {
                    if (x->mode == 4) {                    /* a preview just goes without */
                        oca_ev *e = oca_ev_new(OCA_EV_LISTEN_SKIP);
                        if (e) { e->message_id = x->id; oca_queue_push(ctx->to_ui, e); }
                    }
                    xfer_reset(x);
                } else { x->done += ac.data.len; x->next_seq++; }
            }
        } else if (hdr.msg_type == OCW_MSG_AUDIO_END) {
            ocw_audio_end ae;
            if (ocw_decode_audio_end(&p, &ae) == OCW_OK && ctx && (ctx->xfer->mode == 4 || ctx->xfer->mode == 5) &&
                ae.message_id == ctx->xfer->id) {
                xfer_entry *x = ctx->xfer;
                int whole = x->buf_len && (!x->total || x->done == x->total);
                oca_ev *e = x->mode == 5 ? (whole ? oca_ev_new(OCA_EV_VOICE_PREVIEW) : NULL)
                                        : oca_ev_new(whole ? OCA_EV_LISTEN_AUDIO : OCA_EV_LISTEN_SKIP);
                if (e) {
                    e->message_id = x->id;
                    if (whole) {
                        e->count = (uint32_t)x->buf_len;
                        e->body = (char *)x->buf;
                        x->buf = NULL; x->buf_len = x->buf_cap = 0;
                    }
                    oca_queue_push(ctx->to_ui, e);
                }
                xfer_reset(x);
            }
        } else if (hdr.msg_type == OCW_MSG_WORKSPACE_SETTINGS) {
            /* Read-only, all of them at once: packed for the model as
             * "key\x1fvalue\x1e...". A value holding either separator could
             * not come from an environment variable, and is cut at it. */
            ocw_workspace_settings ws;
            if (ocw_decode_workspace_settings(&p, &ws) != OCW_OK) return -1;
            size_t need = 1;
            for (uint8_t i = 0; i < ws.count; i++) need += ws.keys[i].len + ws.values[i].len + 2;
            oca_ev *e = oca_ev_new(OCA_EV_WORKSPACE_SETTINGS);
            if (e && (e->body = malloc(need)) != NULL) {
                size_t o = 0;
                for (uint8_t i = 0; i < ws.count; i++) {
                    for (size_t k = 0; k < ws.keys[i].len && ws.keys[i].ptr[k] != 0x1f && ws.keys[i].ptr[k] != 0x1e; k++)
                        e->body[o++] = (char)ws.keys[i].ptr[k];
                    e->body[o++] = '\x1f';
                    for (size_t k = 0; k < ws.values[i].len && ws.values[i].ptr[k] != 0x1f && ws.values[i].ptr[k] != 0x1e; k++)
                        e->body[o++] = (char)ws.values[i].ptr[k];
                    e->body[o++] = '\x1e';
                }
                e->body[o] = '\0';
                oca_queue_push(to_ui, e);
            } else if (e) {
                oca_ev_free(e);
            }
        } else if (hdr.msg_type == OCW_MSG_CAPABILITIES) {
            ocw_capabilities caps;
            if (ocw_decode_capabilities(&p, &caps) != OCW_OK) return -1;
            if (ctx->pdm) {
                ctx->pdm->enabled = 0;
                for (uint8_t i = 0; i < caps.count; i++)
                    if (caps.names[i].len == strlen(OCW_CAP_PDM) &&
                        memcmp(caps.names[i].ptr, OCW_CAP_PDM, caps.names[i].len) == 0)
                        ctx->pdm->enabled = 1;
            }
            if (ctx->calls) {
                ctx->calls->tcp_ok = 0;
                for (uint8_t i = 0; i < caps.count; i++)
                    if (caps.names[i].len == strlen(OCW_CAP_CALLS_TCP) &&
                        memcmp(caps.names[i].ptr, OCW_CAP_CALLS_TCP, caps.names[i].len) == 0)
                        ctx->calls->tcp_ok = 1;
            }
            char joined[256] = "";
            size_t used = 0;
            for (uint8_t i = 0; i < caps.count; i++) {
                const ocw_slice *nm = &caps.names[i];
                /* A name holding a comma would split into two on the way back
                 * out; no name the daemon sends has one, so one that does is
                 * dropped rather than misread. */
                if (!nm->len || memchr(nm->ptr, ',', nm->len) || used + nm->len + 2 > sizeof joined) continue;
                if (used) joined[used++] = ',';
                memcpy(joined + used, nm->ptr, nm->len);
                used += nm->len;
                joined[used] = '\0';
            }
            oca_ev *e = oca_ev_new(OCA_EV_CAPABILITIES);
            if (e) {
                e->body = strdup(joined);
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_TTS_INFO) {
            /* What this daemon can say, replaced whole on every connection: a
             * BEGIN and then one event per voice, as the emoji list is. */
            ocw_tts_info ti;
            if (ocw_decode_tts_info(&p, &ti) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_TTS_BEGIN);
            if (e) {
                e->body = slice_dup(ti.model_version);
                e->topic = slice_dup(ti.preview);
                oca_queue_push(to_ui, e);
            }
            for (uint8_t i = 0; i < ti.count; i++) {
                oca_ev *ve = oca_ev_new(OCA_EV_TTS_VOICE);
                if (!ve) break;
                ve->body = slice_dup(ti.voices[i].id);
                ve->topic = slice_dup(ti.voices[i].label);
                ve->preview = slice_dup(ti.voices[i].lang);
                oca_queue_push(to_ui, ve);
            }
        } else if (hdr.msg_type == OCW_MSG_RELEASE_NOTES) {
            /* A build's release notes, as central gave them to the daemon. */
            ocw_release_notes rn;
            if (ocw_decode_release_notes(&p, &rn) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_RELEASE_NOTES);
            if (e) {
                e->size = rn.status;
                e->body = slice_text(rn.body);
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_SYNC_DONE) {
            /* A test harness's barrier: everything sent before it is done. */
            ocw_sync sd;
            if (ocw_decode_sync(&p, &sd) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_SYNC_DONE);
            if (e) { e->message_id = sd.token; oca_queue_push(to_ui, e); }
        } else if (hdr.msg_type == OCW_MSG_AGENT_TOKEN) {
            /* A token, shown once: held for the frontend, which takes it. */
            ocw_agent_token at;
            if (ocw_decode_agent_token(&p, &at) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_AGENT_TOKEN);
            if (e) {
                e->user_id = at.agent_id;
                e->message_id = at.token_id;
                e->body = slice_text(at.token);
                e->topic = slice_text(at.scopes);
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_AGENT_TOKEN_LIST) {
            ocw_agent_token_entry te[OCW_AGENT_TOKEN_LIST_MAX]; uint16_t count = 0; uint64_t aid = 0;
            if (ocw_decode_agent_token_list(&p, &aid, te, OCW_AGENT_TOKEN_LIST_MAX, &count) != OCW_OK) return -1;
            if (count > OCW_AGENT_TOKEN_LIST_MAX) count = OCW_AGENT_TOKEN_LIST_MAX;
            oca_ev *b = oca_ev_new(OCA_EV_AGENT_TOKENS_BEGIN);
            if (b) { b->user_id = aid; oca_queue_push(to_ui, b); }
            for (uint16_t i = 0; i < count; i++) {
                oca_ev *e = oca_ev_new(OCA_EV_AGENT_TOKEN_ROW);
                if (!e) continue;
                e->user_id = aid;
                e->message_id = te[i].token_id;
                e->body = slice_text(te[i].name);
                e->topic = slice_text(te[i].scopes);
                e->preview = slice_text(te[i].last_used_from);
                e->author_id = te[i].created_by;
                e->created_at = te[i].created_at_ms;
                e->server_time = te[i].last_used_at_ms;
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_CONNECTION_REQUEST) {
            ocw_connection_request cr;
            if (ocw_decode_connection_request(&p, &cr) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_CONNECTION_REQUEST);
            if (e) {
                e->preview = slice_text(cr.code);
                e->body = slice_text(cr.client_name);
                e->topic = slice_text(cr.redirect_uri);
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_CONNECTION_DECIDED) {
            ocw_connection_decided cd;
            if (ocw_decode_connection_decided(&p, &cd) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_CONNECTION_DECIDED);
            if (e) { e->status = cd.approved; e->body = slice_text(cd.client_name); oca_queue_push(to_ui, e); }
        } else if (hdr.msg_type == OCW_MSG_CONNECTION_LIST) {
            static ocw_connection_entry ce[OCW_CONNECTION_LIST_MAX];   /* the net thread's alone */
            uint16_t count = 0; uint8_t all = 0;
            if (ocw_decode_connection_list(&p, &all, ce, OCW_CONNECTION_LIST_MAX, &count) != OCW_OK) return -1;
            if (count > OCW_CONNECTION_LIST_MAX) count = OCW_CONNECTION_LIST_MAX;
            oca_ev *b = oca_ev_new(OCA_EV_CONNECTIONS_BEGIN);
            if (b) { b->status = all; oca_queue_push(to_ui, b); }
            for (uint16_t i = 0; i < count; i++) {
                oca_ev *e = oca_ev_new(OCA_EV_CONNECTION_ROW);
                if (!e) continue;
                e->status = all;
                e->message_id = ce[i].connection_id;
                e->user_id = ce[i].user_id;
                e->topic = slice_text(ce[i].user_name);
                e->body = slice_text(ce[i].client_name);
                e->created_at = ce[i].created_at_ms;
                e->server_time = ce[i].last_used_at_ms;
                e->parent_id = ce[i].expires_at_ms;
                e->count = ce[i].lifetime_days;
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_OUTGOING_WEBHOOK_SECRET) {
            /* A webhook's secret, shown once: held for the frontend, which takes it. */
            ocw_outgoing_webhook_secret ws;
            if (ocw_decode_outgoing_webhook_secret(&p, &ws) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_OUTWH_SECRET);
            if (e) {
                e->message_id = ws.webhook_id;
                e->body = slice_text(ws.secret);
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_APP_INFO) {
            ocw_app_info ai;
            if (ocw_decode_app_info(&p, &ai) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_APP_ROW);
            if (e && !(e->app = calloc(1, sizeof *e->app))) { oca_ev_free(e); e = NULL; }
            if (e) {
                oca_app_view *a = e->app;
                a->id = ai.id; a->bot_user_id = ai.bot_user_id; a->by = ai.by; a->at_ms = ai.at_ms;
                a->quarantined_at_ms = ai.quarantined_at_ms;
                a->pending = ai.pending; a->update = ai.update; a->runtime_on = ai.runtime_on;
                snprintf(a->app_key, sizeof a->app_key, "%.*s", (int)ai.app_key.len, (const char *)ai.app_key.ptr);
                snprintf(a->name, sizeof a->name, "%.*s", (int)ai.name.len, (const char *)ai.name.ptr);
                snprintf(a->version, sizeof a->version, "%.*s", (int)ai.version.len, (const char *)ai.version.ptr);
                snprintf(a->installed_version, sizeof a->installed_version, "%.*s", (int)ai.installed_version.len,
                         (const char *)ai.installed_version.ptr);
                snprintf(a->signer, sizeof a->signer, "%.*s", (int)ai.signer.len, (const char *)ai.signer.ptr);
                snprintf(a->secrets_set, sizeof a->secrets_set, "%.*s", (int)ai.secrets_set.len, (const char *)ai.secrets_set.ptr);
                a->hook_set = ai.hook_set;
                a->in_workspace = (uint8_t)(oca_app_describe((const char *)ai.manifest.ptr, ai.manifest.len, a->words,
                                                             sizeof a->words) == 1);
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_APPS_END) {
            ocw_apps_end ae;
            if (ocw_decode_apps_end(&p, &ae) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_APPS_END);
            if (e) oca_queue_push(to_ui, e);
        } else if (hdr.msg_type == OCW_MSG_APP_SECRETS) {
            ocw_app_secrets as;
            if (ocw_decode_app_secrets(&p, &as) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_APP_SECRETS);
            if (e) {
                e->message_id = as.install_id;
                e->body = slice_text(as.bot_token);
                e->topic = slice_text(as.app_level_token);
                e->preview = slice_text(as.signing_secret);
                e->blocks = slice_text(as.client_secret);   /* APP_SECRETS: the OAuth client secret */
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_EPHEMERAL) {
            ocw_ephemeral ep;
            if (ocw_decode_ephemeral(&p, &ep) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_EPHEMERAL);
            if (e) {
                e->message_id = ep.ephemeral_id;
                e->channel_id = ep.channel_id;
                e->author_id = ep.author_id;
                e->server_time = ep.server_time;
                e->parent_id = ep.thread_root;
                slice_into(e->author_name, sizeof e->author_name, ep.author_name);
                slice_into(e->author_icon, sizeof e->author_icon, ep.author_icon);
                e->body = slice_text(ep.body);
                if (ep.blocks.len) e->blocks = slice_text(ep.blocks);
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_MESSAGE_BLOCKS) {
            ocw_message_blocks mb;
            if (ocw_decode_message_blocks(&p, &mb) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_MESSAGE_BLOCKS);
            if (e) {
                e->channel_id = mb.channel_id;
                e->message_id = mb.message_id;
                e->blocks = slice_text(mb.blocks);
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_APP_OPTIONS) {
            ocw_app_options ao;
            if (ocw_decode_app_options(&p, &ao) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_APP_OPTIONS);
            if (e) {
                e->req_id = ao.request;
                e->blocks = slice_text(ao.options);
                e->body = slice_text(ao.error);
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_APP_VIEW) {
            ocw_app_view av;
            if (ocw_decode_app_view(&p, &av) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_APP_VIEW);
            if (e) {
                e->app_op = av.op;
                e->message_id = av.view_id;
                e->app_install = av.install_id;
                e->app_bot = av.bot_user_id;
                e->body = slice_text(av.app_name);
                e->blocks = slice_text(av.view);
                if (av.errors.len) e->app_errors = slice_text(av.errors);
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_APP_COMMANDS) {
            static ocw_app_command_entry ce[OCW_APP_COMMANDS_MAX];
            uint64_t ch = 0; uint16_t n = 0;
            if (ocw_decode_app_commands(&p, &ch, ce, OCW_APP_COMMANDS_MAX, &n) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_APP_COMMANDS);
            if (e) {
                e->channel_id = ch;
                e->app_cmds = n ? calloc(n, sizeof *e->app_cmds) : NULL;
                for (uint16_t i = 0; e->app_cmds && i < n; i++) {
                    oca_app_cmd *a = &e->app_cmds[i];
                    a->install_id = ce[i].install_id;
                    a->bot_user_id = ce[i].bot_user_id;
                    a->kind = ce[i].kind;
                    a->alias = ce[i].alias;
                    a->channel_scoped = ce[i].channel_scoped;
                    snprintf(a->app_key, sizeof a->app_key, "%.*s", (int)ce[i].app_key.len, (const char *)ce[i].app_key.ptr);
                    snprintf(a->app_name, sizeof a->app_name, "%.*s", (int)ce[i].app_name.len, (const char *)ce[i].app_name.ptr);
                    snprintf(a->name, sizeof a->name, "%.*s", (int)ce[i].name.len, (const char *)ce[i].name.ptr);
                    snprintf(a->callback_id, sizeof a->callback_id, "%.*s", (int)ce[i].callback_id.len, (const char *)ce[i].callback_id.ptr);
                    snprintf(a->description, sizeof a->description, "%.*s", (int)ce[i].description.len, (const char *)ce[i].description.ptr);
                    snprintf(a->usage_hint, sizeof a->usage_hint, "%.*s", (int)ce[i].usage_hint.len, (const char *)ce[i].usage_hint.ptr);
                }
                e->n_app_cmds = e->app_cmds ? n : 0;
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_APP_CODE_INFO) {
            ocw_app_code_info ci;
            if (ocw_decode_app_code_info(&p, &ci) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_APP_CODE);
            if (e && !(e->app = calloc(1, sizeof *e->app))) { oca_ev_free(e); e = NULL; }
            if (e) {
                oca_app_view *a = e->app;
                a->id = ci.app.id;
                a->pending = ci.app.pending;
                snprintf(a->app_key, sizeof a->app_key, "%.*s", (int)ci.app.app_key.len, (const char *)ci.app.app_key.ptr);
                snprintf(a->name, sizeof a->name, "%.*s", (int)ci.app.name.len, (const char *)ci.app.name.ptr);
                snprintf(a->version, sizeof a->version, "%.*s", (int)ci.app.version.len, (const char *)ci.app.version.ptr);
                a->in_workspace = (uint8_t)(oca_app_describe((const char *)ci.app.manifest.ptr, ci.app.manifest.len, a->words,
                                                             sizeof a->words) == 1);
                if (ci.user_scope.len) {
                    /* It asks only to act as the person approving: what each scope lets it do. */
                    size_t o = 0;
                    a->words[0] = '\0';
                    for (size_t i = 0; i < ci.user_scope.len;) {
                        const char *s = (const char *)ci.user_scope.ptr + i;
                        size_t l = 0;
                        while (i + l < ci.user_scope.len && s[l] != ' ') l++;
                        const ocw_scope *sc = l ? ocw_scope_find(s, l) : NULL;
                        if (sc && o < sizeof a->words)
                            o += (size_t)snprintf(a->words + o, sizeof a->words - o, "%s%s", o ? "\n" : "", sc->desc);
                        i += l + 1;
                    }
                    e->status = 1;
                }
                e->body = slice_text(ci.code);
                e->topic = slice_text(ci.redirect);
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_APP_REFUSED) {
            ocw_app_refused ar;
            if (ocw_decode_app_refused(&p, &ar) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_APP_REFUSED);
            if (e) { e->body = slice_text(ar.reason); oca_queue_push(to_ui, e); }
        } else if (hdr.msg_type == OCW_MSG_APP_HOOK) {
            ocw_app_hook ah;
            if (ocw_decode_app_hook(&p, &ah) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_APP_HOOK);
            if (e) {
                e->message_id = ah.install_id;
                e->body = slice_text(ah.url);
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_APP_LINKS) {
            static ocw_app_link_entry le[OCW_APP_LINKS_MAX];
            uint16_t count = 0;
            uint8_t all = 0;
            if (ocw_decode_app_links(&p, &all, le, OCW_APP_LINKS_MAX, &count) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_APP_LINKS);
            if (e && count && !(e->links = calloc(count, sizeof *e->links))) { oca_ev_free(e); e = NULL; }
            if (e) {
                for (uint16_t i = 0; i < count; i++) {
                    oca_app_link_view *l = &e->links[i];
                    l->install_id = le[i].install_id;
                    l->user_id = le[i].user_id;
                    l->at_ms = le[i].at_ms;
                    snprintf(l->provider, sizeof l->provider, "%.*s", (int)le[i].provider.len, (const char *)le[i].provider.ptr);
                    snprintf(l->app_name, sizeof l->app_name, "%.*s", (int)le[i].app_name.len, (const char *)le[i].app_name.ptr);
                    snprintf(l->user_name, sizeof l->user_name, "%.*s", (int)le[i].user_name.len, (const char *)le[i].user_name.ptr);
                }
                e->n_links = count;
                e->status = all;
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_APP_GRANTS) {
            static ocw_app_grant_entry ge[OCW_APP_GRANTS_MAX];
            uint16_t count = 0;
            if (ocw_decode_app_grants(&p, ge, OCW_APP_GRANTS_MAX, &count) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_APP_GRANTS);
            if (e && count && !(e->grants = calloc(count, sizeof *e->grants))) { oca_ev_free(e); e = NULL; }
            if (e) {
                for (uint16_t i = 0; i < count; i++) {
                    oca_app_grant_view *g = &e->grants[i];
                    g->install_id = ge[i].install_id;
                    g->granted_ms = ge[i].granted_ms;
                    g->used_ms = ge[i].used_ms;
                    snprintf(g->app_name, sizeof g->app_name, "%.*s", (int)ge[i].app_name.len, (const char *)ge[i].app_name.ptr);
                    snprintf(g->scopes, sizeof g->scopes, "%.*s", (int)ge[i].scopes.len, (const char *)ge[i].scopes.ptr);
                }
                e->n_grants = count;
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_APP_DELEGATES) {
            ocw_app_delegate_entry de[OCW_APP_DELEGATES_MAX];
            uint16_t count = 0;
            if (ocw_decode_app_delegates(&p, de, OCW_APP_DELEGATES_MAX, &count) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_APP_DELEGATES);
            if (e && count && !(e->dels = calloc(count, sizeof *e->dels))) { oca_ev_free(e); e = NULL; }
            if (e) {
                for (uint16_t i = 0; i < count; i++) {
                    snprintf(e->dels[i].fingerprint, sizeof e->dels[i].fingerprint, "%.*s", (int)de[i].fingerprint.len,
                             (const char *)de[i].fingerprint.ptr);
                    e->dels[i].added_ms = de[i].added_ms;
                    e->dels[i].trusted = de[i].trusted;
                }
                e->n_dels = count;
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_OUTGOING_WEBHOOK_LIST) {
            ocw_outgoing_webhook_entry *we = calloc(OCW_OUTWH_LIST_MAX, sizeof *we);
            uint16_t count = 0;
            if (!we) return -1;
            if (ocw_decode_outgoing_webhook_list(&p, we, OCW_OUTWH_LIST_MAX, &count) != OCW_OK) { free(we); return -1; }
            if (count > OCW_OUTWH_LIST_MAX) count = OCW_OUTWH_LIST_MAX;
            oca_ev *b = oca_ev_new(OCA_EV_OUTWH_BEGIN);
            if (b) oca_queue_push(to_ui, b);
            for (uint16_t i = 0; i < count; i++) {
                oca_ev *e = oca_ev_new(OCA_EV_OUTWH_ROW);
                if (!e) continue;
                e->message_id = we[i].webhook_id;
                e->body = slice_text(we[i].url);
                e->topic = slice_text(we[i].events);
                e->preview = slice_text(we[i].disabled_reason);
                e->status = we[i].enabled ? 1 : 0;
                e->author_id = we[i].created_by;
                e->created_at = we[i].created_at_ms;
                if (we[i].n_channels) {
                    e->ids = malloc(we[i].n_channels * sizeof *e->ids);
                    if (e->ids) {
                        memcpy(e->ids, we[i].channels, we[i].n_channels * sizeof *e->ids);
                        e->n_ids = we[i].n_channels;
                    }
                }
                oca_queue_push(to_ui, e);
            }
            free(we);
        } else if (hdr.msg_type == OCW_MSG_WEBHOOK_INFO) {
            ocw_webhook_info wi;
            if (ocw_decode_webhook_info(&p, &wi) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_WEBHOOK_INFO);
            if (e) {
                e->message_id = wi.webhook_id;
                e->channel_id = wi.channel_id;
                e->body = malloc(wi.token.len + 1);
                if (e->body) { memcpy(e->body, wi.token.ptr, wi.token.len); e->body[wi.token.len] = '\0'; }
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_SESSION_LIST) {
            ocw_session_entry se[OCW_MAX_SESSIONS]; uint16_t count = 0;
            if (ocw_decode_session_list(&p, se, OCW_MAX_SESSIONS, &count) != OCW_OK) return -1;
            for (uint16_t i = 0; i < count; i++) {
                oca_ev *e = oca_ev_new(OCA_EV_SESSION_ROW);
                if (!e) continue;
                e->message_id  = se[i].session_id;
                e->server_time = se[i].created_at;
                e->pinned_at   = se[i].last_seen;
                /* channel_id, not count: `count` is an int and an epoch-ms expiry
                 * truncates in it — the field was showing no expiry at all. A spare
                 * 64-bit slot is right there. */
                e->channel_id  = se[i].expires_at;
                e->op          = se[i].current;
                e->body = malloc(se[i].device_label.len + 1);
                if (e->body) {
                    memcpy(e->body, se[i].device_label.ptr, se[i].device_label.len);
                    e->body[se[i].device_label.len] = '\0';
                }
                oca_queue_push(to_ui, e);
            }
            oca_ev *end = oca_ev_new(OCA_EV_SESSIONS_END);
            if (end) oca_queue_push(to_ui, end);
        } else if (hdr.msg_type == OCW_MSG_FILE_CHANNELS) {
            ocw_file_channel_entry fe[OCW_MAX_FILE_CHANNELS]; uint16_t count = 0;
            if (ocw_decode_file_channels(&p, fe, OCW_MAX_FILE_CHANNELS, &count) != OCW_OK) return -1;
            oca_ev *b = oca_ev_new(OCA_EV_FILE_CHANNELS_BEGIN);
            if (b) oca_queue_push(to_ui, b);
            for (uint16_t i = 0; i < count; i++) {
                oca_ev *e = oca_ev_new(OCA_EV_FILE_CHANNEL);
                if (!e) continue;
                e->channel_id = fe[i].channel_id;
                e->count = (int)fe[i].count;
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_PROFILE_INFO) {
            ocw_profile_info pi;
            if (ocw_decode_profile_info(&p, &pi) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_PROFILE_INFO);
            if (e) {
                e->user_id     = pi.user_id;
                e->server_time = pi.status_expires;
                e->message_id  = pi.avatar_id;
                e->op          = pi.role;
                /* Four strings in two slots plus the roster's own name field: packed
                 * with \x1f separators rather than growing oca_ev by four pointers for
                 * one event. Unpacked in model.c, next to the struct it fills. */
                size_t need = pi.display_name.len + pi.status_emoji.len +
                              pi.status_text.len + pi.title.len + pi.timezone.len +
                              pi.full_name.len + pi.pronouns.len + pi.phone.len +
                              pi.voice_id.len + pi.pronunciation.len + 20;
                e->body = malloc(need);
                if (e->body) {
                    int k = snprintf(e->body, need,
                                     "%.*s\x1f%.*s\x1f%.*s\x1f%.*s\x1f%.*s\x1f%.*s\x1f%.*s\x1f%.*s\x1f%.*s\x1f%.*s",
                                     (int)pi.display_name.len, (const char *)pi.display_name.ptr,
                                     (int)pi.status_emoji.len, (const char *)pi.status_emoji.ptr,
                                     (int)pi.status_text.len,  (const char *)pi.status_text.ptr,
                                     (int)pi.title.len,        (const char *)pi.title.ptr,
                                     (int)pi.timezone.len,     (const char *)pi.timezone.ptr,
                                     (int)pi.full_name.len,    (const char *)pi.full_name.ptr,
                                     (int)pi.pronouns.len,     (const char *)pi.pronouns.ptr,
                                     (int)pi.phone.len,        (const char *)pi.phone.ptr,
                                     (int)pi.voice_id.len,     (const char *)pi.voice_id.ptr,
                                     (int)pi.pronunciation.len, (const char *)pi.pronunciation.ptr);
                    (void)k;
                }
                /* The values for the workspace's own fields, beside the rest. */
                if (pi.n_fields && (e->pfs = calloc(pi.n_fields, sizeof *e->pfs)) != NULL) {
                    for (uint8_t i = 0; i < pi.n_fields; i++) {
                        e->pfs[i].id = pi.fields[i].field_id;
                        snprintf(e->pfs[i].text, sizeof e->pfs[i].text, "%.*s",
                                 (int)pi.fields[i].value.len, (const char *)pi.fields[i].value.ptr);
                    }
                    e->n_pfs = pi.n_fields;
                }
                e->ooo_start = pi.ooo_start;
                e->ooo_end = pi.ooo_end;
                snprintf(e->ooo_message, sizeof e->ooo_message, "%.*s",
                         (int)pi.ooo_message.len, (const char *)pi.ooo_message.ptr);
                oca_queue_push(to_ui, e);
            }
            /* My whole profile, asked for so one field can change: sent back
             * as it came, with the voice waiting for it. */
            if (ctx->pp && ctx->pp->on && ctx->pp->me && pi.user_id == ctx->pp->me) {
                uint8_t sbuf[1024]; ocw_wbuf sw; ocw_wbuf_init(&sw, sbuf, sizeof sbuf);
                ocw_set_profile sp = { pi.full_name, pi.title, pi.pronouns, pi.phone, pi.timezone,
                                      ocw_slice_str(ctx->pp->voice), pi.pronunciation };
                if (ocw_encode_set_profile(&sw, ctx->version, &sp) == OCW_OK &&
                    write_all(ctx->link, sbuf, sw.len, ctx->stop) == 0)
                    ctx->pp->on = 0;
            }
        } else if (hdr.msg_type == OCW_MSG_INVITE_LIST) {
            /* Cap-safe like the webhook list above: the decoder drains the
             * whole frame and keeps what fits, so an over-long list cannot desync
             * the stream. */
            ocw_invite_entry iv[OCW_MAX_INVITES]; uint16_t count = 0;
            if (ocw_decode_invite_list(&p, iv, OCW_MAX_INVITES, &count) != OCW_OK) return -1;
            for (uint16_t i = 0; i < count; i++) {
                oca_ev *e = oca_ev_new(OCA_EV_INVITE_ROW);
                if (!e) continue;
                e->message_id  = iv[i].invite_id;
                e->op          = iv[i].role;
                e->server_time = iv[i].expires_at;
                e->user_id     = iv[i].created_by;
                e->uses        = iv[i].uses;
                e->used        = iv[i].used;
                oca_queue_push(to_ui, e);
            }
            oca_ev *end = oca_ev_new(OCA_EV_INVITE_END);
            if (end) oca_queue_push(to_ui, end);
        } else if (hdr.msg_type == OCW_MSG_INVITE_REVOKED) {
            ocw_revoke_invite rv;
            if (ocw_decode_invite_revoked(&p, &rv) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_INVITE_REVOKED);
            if (e) { e->message_id = rv.invite_id; oca_queue_push(to_ui, e); }
        } else if (hdr.msg_type == OCW_MSG_WEBHOOK_LIST) {
            ocw_webhook_list_entry we[256]; uint16_t count = 0;
            if (ocw_decode_webhook_list(&p, we, 256, &count) != OCW_OK) return -1;
            if (count > 256) count = 256;
            for (uint16_t i = 0; i < count; i++) {
                oca_ev *e = oca_ev_new(OCA_EV_WEBHOOK);
                if (!e) continue;
                e->message_id = we[i].webhook_id;
                e->channel_id = we[i].channel_id;
                e->op = we[i].disabled;
                e->body = malloc(we[i].label.len + 1);
                if (e->body) { memcpy(e->body, we[i].label.ptr, we[i].label.len); e->body[we[i].label.len] = '\0'; }
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_WEBHOOK_DELETED) {
            ocw_webhook_deleted wd;
            if (ocw_decode_webhook_deleted(&p, &wd) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_WEBHOOK_DELETED);
            if (e) { e->message_id = wd.webhook_id; oca_queue_push(to_ui, e); }
        } else if (hdr.msg_type == OCW_MSG_STT_INFO) {
            ocw_stt_info si;
            if (ocw_decode_stt_info(&p, &si) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_STT_INFO);
            if (e) {
                e->body = slice_dup(si.model_version);
                e->topic = slice_dup(si.lang);
                e->count = si.max_segment_ms;
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_STT_TEXT) {
            ocw_stt_text st;
            if (ocw_decode_stt_text(&p, &st) != OCW_OK) return -1;
            oca_ev *e = oca_ev_new(OCA_EV_STT_TEXT);
            if (e) {
                e->count = st.segment_id;
                e->message_id = st.message_id;
                e->body = slice_dup(st.text);
                stt_where(ctx, st.segment_id, e);
                oca_queue_push(to_ui, e);
            }
        } else if (hdr.msg_type == OCW_MSG_SEND_ACK) {
            /* The server has durably accepted a send: clear it from the outbox so
             * it isn't resent (REQ-102). The matching BROADCAST already folded it
             * into the model. */
            /* Gated on the OUTBOX, and nothing else. It used to require ctx->store
             * as well -- the local persistence store, which this has nothing to do
             * with -- so a client without one (the TUI unpersisted, every test
             * client) never cleared a single row: the count only grew, and every
             * reconnect resent the whole history of the process for the daemon to
             * dedup. */
            ocw_send_ack ack;
            int acked = ocw_decode_send_ack(&p, &ack) == OCW_OK;
            oca_cmd *post = acked && ctx ? post_take(ctx->xq, ack.idem) : NULL;
            if (post) { post_done(ctx, post); oca_cmd_free(post); }
            if (acked && ctx && ctx->obox) {
                int keep = 0;
                for (size_t i = 0; i < ctx->obox->n; i++) {
                    if (!ctx->obox->v[i]->pin || memcmp(ctx->obox->v[i]->idem, ack.idem, OCW_IDEM_SIZE) != 0) continue;
                    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
                    ocw_pin pn = { ack.channel_id, ack.message_id, OCW_PIN_ADD };
                    /* Not written, it stays: resent on the next connection, it
                     * is acknowledged again, and pinned then. */
                    keep = ocw_encode_pin(&w, OCW_PROTOCOL_VERSION, &pn) == OCW_OK && write_all(ctx->link, buf, w.len, ctx->stop) != 0;
                }
                if (!keep) obox_remove(ctx->obox, ack.idem);
            }
        } else if (hdr.msg_type == OCW_MSG_ERROR) {
            ocw_error err;
            int whole = ocw_decode_error(&p, &err) == OCW_OK;
            /* A post's message refused: said below as any refusal is, and then the post failed, none of its files to blame. */
            oca_cmd *post = whole && ctx && err.context.len == OCW_IDEM_SIZE ? post_take(ctx->xq, err.context.ptr) : NULL;
            const oca_cmd *kept = whole && ctx && err.context.len == OCW_IDEM_SIZE ? obox_find(ctx->obox, err.context.ptr) : NULL;
            const int making = ctx && ctx->obox && ctx->obox->n_making;
            /* A channel not made: refused naming no channel, there being none. It
             * is said as any refusal is, below. */
            if (whole && ctx && ctx->obox && ctx->obox->n_making && err.context.len == 8 && memcmp(err.context.ptr, "\0\0\0\0\0\0\0", 8) == 0 &&
                (err.code == OCW_ERR_CHANNEL_EXISTS || err.code == OCW_ERR_INVALID_CHANNEL || err.code == OCW_ERR_INTERNAL))
                made(ctx->obox, to_ui, 0, 0, err.code);
            if (!whole) {
                /* Malformed: nothing to act on. */
            } else if (err.context.len == 4 && !err.fatal) {
                /* A refused voice-input segment: its id, not an attachment's or a
                 * send's, is the context. The frontend says what it means. */
                oca_ev *e = oca_ev_new(OCA_EV_STT_ERROR);
                if (e) {
                    e->count = (uint32_t)err.context.ptr[0] << 24 | (uint32_t)err.context.ptr[1] << 16 |
                               (uint32_t)err.context.ptr[2] << 8 | err.context.ptr[3];
                    e->size = err.code;
                    stt_where(ctx, e->count, e);
                    oca_queue_push(to_ui, e);
                }
            } else if (err.context.len == OCW_IDEM_SIZE &&
                       ((kept && err.code != OCW_ERR_SEND_RATE_LIMITED && err.code != OCW_ERR_INTERNAL) ||
                        err.code == OCW_ERR_DLP_BLOCKED || err.code == OCW_ERR_DLP_UNAVAILABLE)) {
                /* A message refused for good: it leaves the outbox -- resent, it
                 * would only be refused again -- and its text goes back to its
                 * composer, to change and send. Past the rate, or a fault of the
                 * daemon's, it stays for the next connection (below). */
                oca_ev *e = oca_ev_new(OCA_EV_SEND_REFUSED);
                if (e) {
                    char say[OCA_DLP_SAY_MAX];
                    const char *t = ocw_error_text(err.code);
                    if (err.code == OCW_ERR_DLP_BLOCKED && err.message.len)
                        snprintf(say, sizeof say, "Not sent: %.*s", (int)err.message.len, (const char *)err.message.ptr);
                    else snprintf(say, sizeof say, "%s", t ? t : "the workspace refused that");
                    e->preview = strdup(say);
                    e->err_code = err.code;
                    if (kept && kept->type != OCA_CMD_POST_POLL && !kept->sealed) {
                        e->channel_id = kept->channel_id;
                        e->parent_id = kept->type == OCA_CMD_REPLY ? kept->message_id : 0;
                        e->body = kept->body ? strdup(kept->body) : NULL;
                    }
                    oca_queue_push(to_ui, e);
                }
                if (kept) obox_remove(ctx->obox, err.context.ptr);
            } else if (err.code == OCW_ERR_DM_EXISTS && err.context.len == 8) {
                /* Adding to a DM would make a second conversation of people who
                 * have one: that one, for the frontend to open. */
                oca_ev *e = oca_ev_new(OCA_EV_DM_EXISTS);
                for (int i = 0; e && i < 8; i++) e->channel_id = e->channel_id << 8 | err.context.ptr[i];
                if (e) oca_queue_push(to_ui, e);
            } else if (err.code == OCW_ERR_RELEASE_NOTES_UNAVAILABLE) {
                /* The daemon could not get them: the card offers the page. */
                oca_ev *e = oca_ev_new(OCA_EV_RELEASE_NOTES);
                if (e) { e->size = 0; oca_queue_push(to_ui, e); }
            } else if (ctx && ctx->xfer->mode == 7 &&
                       (err.code == OCW_ERR_PREVIEW_MISSING || err.code == OCW_ERR_PREVIEW_RUNG)) {
                /* No preview at that rung (ARCH-137): the original instead,
                 * and nothing said -- this is the ordinary case for a small
                 * image, a GIF, or one uploaded before previews. */
                if (ctx->xfer->pdf) xfer_reset(ctx->xfer); else preview_fall_back(ctx);
            } else if (err.code == OCW_ERR_CALL_UNAVAILABLE || err.code == OCW_ERR_CALL_FULL ||
                       err.code == OCW_ERR_NOT_CALL_STARTER || err.code == OCW_ERR_NOT_IN_CALL ||
                       err.code == OCW_ERR_CALL_SUBJECT || err.code == OCW_ERR_RECORDING_UNAVAILABLE ||
                       (err.code == OCW_ERR_NOT_A_MEMBER && err.message.len == 24 &&
                        memcmp(err.message.ptr, "not invited to this call", 24) == 0)) {
                /* A call request refused (REQ-150, REQ-305): the call view says
                 * why, in its own words, rather than a status line. */
                /* ...unless it refused a rejoin that will be tried again (a
                 * full call): that is "reconnecting", not an error. */
                int again = ctx->calls && oca_callsig_refused(ctx->calls, to_ui, err.code);
                oca_ev *e = again ? NULL : oca_ev_new(OCA_EV_CALL_ERROR);
                if (e) { e->size = err.code; oca_queue_push(to_ui, e); }
            } else {
                /* The code's meaning, in this client's words: the server's own
                 * text is its to choose, and says less. The storage conditions
                 * read as what they are -- "this file was reclaimed", "the
                 * server is out of space" -- not as a bug (REQ-215/216). */
                const char *t = ocw_error_text(err.code);
                /* A content check's refusal says the workspace's reason (DLP.md). */
                char said[OCA_DLP_SAY_MAX];
                if (err.code == OCW_ERR_DLP_BLOCKED && err.message.len) {
                    snprintf(said, sizeof said, "Not sent: %.*s", (int)err.message.len, (const char *)err.message.ptr);
                    t = said;
                }
                /* A fatal one ends the connection, which the banner says: a notice
                 * as well would come or not by whether the screen looked between. */
                if (!err.fatal) push_err_ex(to_ui, OCA_CERR_REFUSED, err.code, t ? t : "the workspace refused that");
                /* An error ABOUT THE TRANSFER aborts it; abandon the local file.
                 *
                 * It used to abort on *any* error that happened to arrive while a
                 * transfer was running, which desynchronised the two ends: the
                 * client freed its slot and the daemon did not, so every later
                 * upload on that connection was refused with `transfer error`
                 * (netloop.c rejects UPLOAD_BEGIN when `c->xfer.state !=
                 * XFER_NONE`). The trigger was ordinary and unrelated — a
                 * "channel already exists" landing mid-upload was enough — and
                 * the symptom appeared much later and nowhere near the cause,
                 * as custom emoji and avatars silently failing to upload.
                 *
                 * The daemon already distinguishes these: send_transfer_error()
                 * puts the attachment id in `context`, and the codes below are
                 * the ones it uses. Everything else is somebody else's error and
                 * must leave the transfer alone. */
                uint64_t about = 0;
                for (int i = 0; err.context.len == 8 && i < 8; i++) about = about << 8 | err.context.ptr[i];
                int about_transfer = post || kept ? 0 :
                    /* A fetch refused by its id is over, whatever the reason: what
                     * is not listed here too, or nothing would follow it. */
                    (ctx && (ctx->xfer->mode == 2 || ctx->xfer->mode == 7) && about && about == ctx->xfer->id) ||
                    (ctx && err.context.len == 8 && upload_refused(ctx->xfer, err.code, about, making)) ||
                    err.code == OCW_ERR_TRANSFER_PROTOCOL   ||
                    err.code == OCW_ERR_ATTACHMENT_TOO_LARGE ||
                    err.code == OCW_ERR_ATTACHMENT_GONE      ||
                    err.code == OCW_ERR_UNKNOWN_ATTACHMENT   ||
                    err.code == OCW_ERR_STORAGE_FULL         ||
                    /* A file the workspace's content check refused (DLP.md). */
                    err.code == OCW_ERR_DLP_BLOCKED          ||
                    err.code == OCW_ERR_DLP_UNAVAILABLE      ||
                    /* A video message refused at ATTACH_MEDIA_SET (REQ-164). */
                    (ctx && ctx->xfer->mode == 3 &&
                     (err.code == OCW_ERR_MEDIA_INVALID || err.code == OCW_ERR_MEDIA_TOO_LARGE)) ||
                    /* Speech this daemon will not produce (REQ-294/295): the
                     * message has nothing to say, or read-aloud is off or busy. */
                    (ctx && (ctx->xfer->mode == 4 || ctx->xfer->mode == 5) &&
                     (err.code == OCW_ERR_NOT_RENDERABLE || err.code == OCW_ERR_TTS_UNAVAILABLE ||
                      err.code == OCW_ERR_FORBIDDEN || err.code == OCW_ERR_UNKNOWN_MESSAGE)) ||
                    /* A copy the daemon will not make (ARCH-135): export off or
                     * busy, not a video message, not the caller's to read, or
                     * the transcode failed. */
                    (ctx && ctx->xfer->mode == 6 &&
                     (err.code == OCW_ERR_EXPORT_UNAVAILABLE || err.code == OCW_ERR_MEDIA_INVALID ||
                      err.code == OCW_ERR_FORBIDDEN || err.code == OCW_ERR_INTERNAL));
                /* An upload the daemon gave up on is a failure for its job, which
                 * a frontend following the tag must see. The status line above
                 * already says why, so the notice carries no text of its own. */
                if (ctx && ctx->xfer->mode == 1 && about_transfer) xfer_notice(ctx, 2, NULL);
                /* The export says plainly why, and the queue moves on. */
                if (ctx && ctx->xfer->mode == 6 && about_transfer)
                    xfer_notice(ctx, 2, err.code == OCW_ERR_EXPORT_UNAVAILABLE ? OCA_EXPORT_UNAVAILABLE_TEXT
                                        : err.code == OCW_ERR_MEDIA_INVALID ? "That isn't a video message that can be exported"
                                        : err.code == OCW_ERR_ATTACHMENT_GONE ? "That video is no longer available"
                                        : "The copy could not be made");
                if (ctx && ctx->xfer->mode == 3 && about_transfer) {
                    int snip = ctx->xq->active && ctx->xq->active->type == OCA_CMD_POST_SNIPPET;
                    int clip = ctx->xq->active && ctx->xq->active->type == OCA_CMD_POST_AUDIO_CLIP;
                    if (clip) xfer_notice(ctx, 2, err.code == OCW_ERR_MEDIA_TOO_LARGE ? "audio clip: larger than this server accepts"
                                                                                       : "audio clip refused by the server");
                    else xfer_notice(ctx, 2, err.code == OCW_ERR_MEDIA_TOO_LARGE
                                        ? (snip ? "snippet: larger than 1 MB"
                                                : "video message: larger than this server accepts")
                                        : (snip ? "snippet refused by the server"
                                                : "video message refused by the server"));
                }
                /* Talking mode moves on: the queue is what matters, not this
                 * one message (ARCH-111). The reason travels so a frontend can
                 * say something once rather than for every message. */
                if (ctx && ctx->xfer->mode == 4 && about_transfer) {
                    oca_ev *le = oca_ev_new(OCA_EV_LISTEN_SKIP);
                    if (le) {
                        le->message_id = ctx->xfer->id;
                        le->status = err.code;
                        oca_queue_push(ctx->to_ui, le);
                    }
                }
                if (ctx && ctx->xfer->mode != 0 && about_transfer) xfer_reset(ctx->xfer);
                if (err.fatal) { oca_cmd_free(post); return -1; }
            }
            if (post) {
                post_notice(ctx, post, 2, post->type == OCA_CMD_POST_FILES ? post->n_paths : 1, NULL);
                oca_cmd_free(post);
            }
        }
        /* SEND_ACK and others are ignored in the Phase 1 skeleton. */
    }
}

/* ---- the thread ---- */

enum { RC_STOP = 0, RC_LOST = 1, RC_FATAL = 2, RC_CERT_CHANGED = 3,
       RC_BROWSER = 4, /* the person is in their browser; wait for them, then connect again */
       /* The workspace PUBLISHED a fingerprint and the daemon presented something
        * else (ARCH-10). Distinct from CERT_CHANGED: nothing changed and there is
        * nothing to re-trust -- this is the first connection, refused because the
        * certificate is not the one the workspace says is its own. */
       RC_CERT_UNPUBLISHED = 5,
       /* A certificate no trusted root vouches for, and nothing else trusts it:
        * the person has not said to (ARCH-10). The fingerprint is shown to them. */
       RC_CERT_UNTRUSTED = 6,
       /* A stepped connection waits for the clock in its device flow, and is
        * carried on by a later step (oca_net_step). */
       RC_PENDING = 7,
       RC_SERVING = 8,   /* signed in: the connection serves */
       RC_DEVICE = 9,    /* the device flow comes before AUTH */
       RC_VERSION = 10 };/* the versions differ: final, but the session is not in doubt */

/* Checking a certificate defends against a network man-in-the-middle
 * substituting the server's. A loopback connection never leaves the host, so
 * there is no MITM vector, and asking about it would only raise false alarms
 * across local daemon restarts (each fresh daemon self-signs a new cert). So a
 * loopback certificate is accepted as it is (ARCH-10) — matching how tools skip
 * TLS verification for localhost. */
/* This machine, in any spelling (resolve.h). */
static int is_loopback(const char *host) { return oca_addr_is_loopback(host); }

/* The daemon builds the authorize URL (AUTH.md §8.1), and the client opens it only
 * over https — or plain http to loopback, which is a developer's relay. */
static int url_is_openable(const char *u) {
    if (strncmp(u, "https://", 8) == 0) return 1;
    static const char *const LOCAL[] = { "http://127.0.0.1", "http://localhost", "http://[::1]" };
    for (size_t i = 0; i < sizeof LOCAL / sizeof LOCAL[0]; i++) {
        size_t l = strlen(LOCAL[i]);
        if (strncmp(u, LOCAL[i], l) == 0 && (u[l] == ':' || u[l] == '/' || u[l] == '\0')) return 1;
    }
    return 0;
}

/* What to tell a person about a refused sign-in. */
static const char *auth_error_text(uint16_t code, int reconnecting) {
    switch (code) {
    case OCW_ERR_AUTH_NOT_ALLOWED:        return "this account isn't allowed in this workspace";
    case OCW_ERR_AUTH_USE_PROVIDER:       return "this address signs in here with Google or Microsoft: use that";
    case OCW_ERR_AUTH_RATE_LIMITED:       return "too many attempts: try again in a minute";
    case OCW_ERR_USER_LIMIT:              return "this workspace is full";
    case OCW_ERR_AUTH_SOURCE_UNAVAILABLE: return "this way of signing in isn't available right now";
    case OCW_ERR_AUTH_REQUIRED:           return "this workspace doesn't sign in that way";
    /* A token the workspace refused -- a provider's that failed its checks --
     * said as such, apart from a provider that could not be reached. */
    case OCW_ERR_AUTH_INVALID_TOKEN:      return reconnecting ? "session expired: please sign in again" : "the sign-in was not accepted";
    default: return reconnecting ? "session expired: please sign in again" : "auth failed";
    }
}

/* The daemon's origin as a browser names it: the name its certificate was
 * checked for (set_expected_name), or its address, and the port unless 443. */
static int daemon_authority(const oca_net *n, char *name, size_t ncap, char *auth, size_t acap) {
    char port[8] = "";
    if (n->port != 443) snprintf(port, sizeof port, "%d", n->port);
    if (!oca_sni_name(n->ws_key[0] ? n->ws_key : n->host, name, ncap)) name[0] = '\0';
    return oct_url_hostheader(name[0] ? name : n->host, port, auth, acap);
}

static void device_forget(oca_net *n) {
    oca_signin_wipe(n->device_secret, sizeof n->device_secret);
    n->device_interval = 0;
    n->device_due = 0;
}

/* A device code's wait (AUTH.md §8.11), on this connection: ask for a code if
 * there is none yet, publish it for the frontend, then poll at the interval the
 * daemon keeps. 0 once the token is in n->oidc_token; else the RC_ to end the
 * attempt with -- a dropped connection keeps the code, and the next one polls
 * on with it. */
static int device_flow(oca_net *n, net_link *conn, ocw_framebuf *fb, uint16_t negotiated) {
    ocw_header hdr; ocw_rbuf p;
    if (!n->device_secret[0]) {
        char challenge[OCA_SIGNIN_CHALLENGE_LEN + 1];
        if (oca_signin_verifier(n->verifier, challenge) != 0) {
            push_err_ex(n->to_ui, OCA_CERR_LOCAL, 0, "could not start a sign-in on this computer");
            return RC_FATAL;
        }
        uint8_t bb[256]; ocw_wbuf bw; ocw_wbuf_init(&bw, bb, sizeof bb);
        ocw_auth_device_begin b = { ocw_slice_str(OCW_SOURCE_ID_LOCAL), ocw_slice_str(challenge) };
        if (ocw_encode_auth_device_begin(&bw, OCW_PROTOCOL_VERSION, &b) != OCW_OK ||
            write_all(conn, bb, bw.len, &n->stop) != 0 ||
            read_one(conn, fb, &hdr, &p, &n->stop) != 0 || hdr.version != negotiated) return RC_LOST;
        if (hdr.msg_type != OCW_MSG_AUTH_DEVICE) {
            ocw_error er0; uint16_t code = 0;
            if (hdr.msg_type == OCW_MSG_ERROR && ocw_decode_error(&p, &er0) == OCW_OK) code = er0.code;
            push_err_ex(n->to_ui, OCA_CERR_AUTH, code, code == OCW_ERR_AUTH_RATE_LIMITED ? "too many sign-in codes waiting: try again later"
                                                               : auth_error_text(code, 0));
            return RC_FATAL;
        }
        ocw_auth_device d;
        if (ocw_decode_auth_device(&p, &d) != OCW_OK || d.device_code.len >= sizeof n->device_secret ||
            d.user_code.len > 16 || d.verification_path.len == 0 || d.verification_path.len > 64 ||
            d.verification_path.ptr[0] != '/') return RC_FATAL;
        memcpy(n->device_secret, d.device_code.ptr, d.device_code.len);
        n->device_secret[d.device_code.len] = '\0';
        n->device_interval = d.interval_s ? d.interval_s : 5;
        /* Where the person goes: the daemon's own https origin, under the name
         * its certificate was checked for. A daemon no authority vouches for
         * gets a browser's warning there, so its fingerprint -- the one this
         * client accepted -- goes along, to be checked against it. */
        char name[256], auth[300], url[600], ucode[20];
        snprintf(ucode, sizeof ucode, "%.*s", (int)d.user_code.len, (const char *)d.user_code.ptr);
        ocs_mutex_lock(&n->accept_mu);
        int ca = n->accepted_ca;
        unsigned char fp[OCN_TLS_FINGERPRINT_LEN];
        memcpy(fp, n->accepted_fp, sizeof fp);
        ocs_mutex_unlock(&n->accept_mu);
        if (daemon_authority(n, name, sizeof name, auth, sizeof auth) != 0) return RC_FATAL;
        int w = snprintf(url, sizeof url, "https://%s%.*s?code=%s", auth, (int)d.verification_path.len,
                         (const char *)d.verification_path.ptr, ucode);
        if (w < 0 || (size_t)w >= sizeof url) return RC_FATAL;
        char fphex[OCN_TLS_FINGERPRINT_LEN * 2 + 1] = "";
        if (!ca) for (int i = 0; i < OCN_TLS_FINGERPRINT_LEN; i++) snprintf(fphex + 2 * i, 3, "%02x", fp[i]);
        n->signin_cancel = 0;
        oca_ev *e = oca_ev_new(OCA_EV_AUTH_DEVICE);
        if (e) {
            e->body = strdup(url);
            e->topic = strdup(ucode);
            e->preview = strdup(fphex);
            e->count = d.expires_in_s;
            oca_queue_push(n->to_ui, e);
        }
    }
    for (;;) {
        /* The interval, on the one clock (so a test that holds it moves it),
         * watching for a stop or a cancel. When it falls due is kept on the
         * client, so a stepped connection that comes back before then waits
         * for the same moment rather than a new interval. */
        if (!n->device_due) n->device_due = oca_model_now_ms() + (uint64_t)n->device_interval * 1000u;
        while (oca_model_now_ms() < n->device_due) {
            if (n->stop) return RC_STOP;
            if (n->signin_cancel) {
                device_forget(n);
                push_err_ex(n->to_ui, OCA_CERR_SIGNIN_CANCELLED, 0, "sign-in cancelled");
                return RC_FATAL;
            }
            if (n->step) return RC_PENDING;
            ocs_nanosleep(20 * 1000 * 1000);
        }
        n->device_due = 0;
        uint8_t pb[128]; ocw_wbuf pw; ocw_wbuf_init(&pw, pb, sizeof pb);
        ocw_auth_device_poll dp = { ocw_slice_str(n->device_secret) };
        if (ocw_encode_auth_device_poll(&pw, OCW_PROTOCOL_VERSION, &dp) != OCW_OK ||
            write_all(conn, pb, pw.len, &n->stop) != 0 ||
            read_one(conn, fb, &hdr, &p, &n->stop) != 0 || hdr.version != negotiated) return RC_LOST;
        if (hdr.msg_type == OCW_MSG_AUTH_DEVICE_TOKEN) {
            ocw_auth_device_token t;
            if (ocw_decode_auth_device_token(&p, &t) != OCW_OK || !(n->oidc_token = malloc(t.token.len + 1)))
                return RC_FATAL;
            memcpy(n->oidc_token, t.token.ptr, t.token.len);
            n->oidc_token[t.token.len] = '\0';
            snprintf(n->source_id, sizeof n->source_id, "%s", OCW_SOURCE_ID_LOCAL);
            device_forget(n);
            return 0;
        }
        ocw_error er0; uint16_t code = 0;
        if (hdr.msg_type == OCW_MSG_ERROR && ocw_decode_error(&p, &er0) == OCW_OK) code = er0.code;
        if (code == OCW_ERR_AUTH_PENDING) continue;
        if (code == OCW_ERR_AUTH_SLOW_DOWN) { n->device_interval += 5; continue; }
        device_forget(n);
        push_err_ex(n->to_ui, OCA_CERR_AUTH, code, code == OCW_ERR_AUTH_DENIED  ? "the sign-in was refused on the sign-in page" :
                           code == OCW_ERR_AUTH_EXPIRED ? "the sign-in code expired: start again" :
                                                         auth_error_text(code, 0));
        return RC_FATAL;
    }
}

/* Where the browser goes for one of the daemon's pages (AUTH.md §8.10): the
 * daemon itself, when a trusted authority vouched for its certificate -- the
 * page then has the workspace's own origin, which password managers and
 * passkeys key on; otherwise `lb`'s tunnel, carrying the pages to the very
 * certificate this client accepted. -1 before any connection got that far. */
static int page_url(oca_net *n, oca_loopback *lb, const char *path, char *out, size_t cap) {
    /* A client with an origin of its own (the web client, served by the daemon
     * whose pages these are) answers from it. */
    int own = oca_net_own_page_url(lb, path, out, cap);
    if (own <= 0) return own;
    ocs_mutex_lock(&n->accept_mu);
    int have = n->accepted, ca = n->accepted_ca;
    oca_tunnel_target t;
    memset(&t, 0, sizeof t);
    memcpy(t.fp, n->accepted_fp, sizeof t.fp);
    ocs_mutex_unlock(&n->accept_mu);
    if (!have) return -1;
    if (daemon_authority(n, t.name, sizeof t.name, t.authority, sizeof t.authority) != 0) return -1;
    int w;
    if (ca) {
        w = snprintf(out, cap, "https://%s%s", t.authority, path);
    } else {
        if (!lb) return -1;
        snprintf(t.host, sizeof t.host, "%s", n->host);
        t.port = n->port;
        oca_loopback_set_tunnel(lb, &t);
        char base[128];
        if (oca_loopback_tunnel_base(lb, base, sizeof base) != 0) return -1;
        w = snprintf(out, cap, "%s%s", base, path);
    }
    return w < 0 || (size_t)w >= cap ? -1 : 0;
}

/* Tell the waiting browser tab how its sign-in went, and let it go. */
static void step_keep_page(oca_net *n, const oca_loopback *lb);

static void signin_answer(oca_net *n, oca_loopback_outcome outcome, const char *why) {
    if (!n->answer_lb) return;
    oca_loopback_answer(n->answer_lb, outcome, why);
    step_keep_page(n, n->answer_lb);   /* a stepped connection's test reads what the tab was told */
    oca_loopback_close(n->answer_lb);
    n->answer_lb = NULL;
}

static void signin_forget(oca_net *n) {
    oca_loopback_close(n->loopback);
    n->loopback = NULL;
    oca_signin_wipe(n->verifier, sizeof n->verifier);
    if (n->oidc_token) { oca_signin_wipe(n->oidc_token, strlen(n->oidc_token)); free(n->oidc_token); }
    n->oidc_token = NULL;
    oca_signin_wipe(n->oidc_state, sizeof n->oidc_state);
}

/* Ask a workspace how it signs people in, before anyone has typed anything
 * (AUTH.md §8.1): connect, shake hands, read the challenge, leave. No pin is
 * enforced and none is stored — nothing secret is sent, and what comes back only
 * decides which controls to draw; the connection that signs in checks the pin. */
int oca_net_probe(const char *workspace, const char *host, int port, oca_signin_source *out, int max) {
    oca_cert_seen *unused = malloc(sizeof *unused);   /* large for a stack */
    if (!unused) return OCA_PROBE_UNREACHABLE;
    int rc = oca_net_probe_ex(workspace, host, port, NULL, NULL, out, max, unused, NULL);
    free(unused);
    return rc;
}

/* Describe a certificate for the person to judge: fingerprint in hex, and the
 * certificate if it fits. */
static void cert_seen_fill(oca_cert_seen *s, const unsigned char fp[OCN_TLS_FINGERPRINT_LEN],
                           const uint8_t *der, size_t len) {
    for (int i = 0; i < OCN_TLS_FINGERPRINT_LEN; i++) snprintf(s->fp_hex + 2 * i, 3, "%02x", fp[i]);
    s->der_len = 0;
    if (der && len <= sizeof s->der) {
        memcpy(s->der, der, len);
        s->der_len = len;
    }
}

static const char *g_app = "App";
void oca_net_app_name(const char *name) { g_app = name; }

/* What this device calls itself to the workspace, for its owner's list of
 * devices and the notice of a new one: "Desktop app on Windows (LAPTOP)". */
static void device_label(char *out, size_t cap) {
    char host[64];
    const char *os = ocs_os_name();
    ocs_host_name(host, sizeof host);
    snprintf(out, cap, "%s%s%s%s%s%s", g_app, os[0] ? " on " : "", os, host[0] ? " (" : "", host, host[0] ? ")" : "");
}

/* The probe's exchange once a connection is up: HELLO, then the WELCOME (or
 * REJECT) and AUTH_CHALLENGE it is answered with, read into `out`. The number
 * of sources written, or OCA_PROBE_*. */
static int probe_answer(net_link *l, ocw_framebuf *fb, atomic_int *stop, oca_signin_source *out, int max) {
    uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_hello h = { OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION, ocw_slice_str("openchime-client/0.1") };
    if (ocw_encode_hello(&w, &h) != OCW_OK || write_all(l, buf, w.len, stop) != 0) return OCA_PROBE_UNREACHABLE;
    ocw_header hdr; ocw_rbuf p;
    if (read_one(l, fb, &hdr, &p, stop) != 0) return OCA_PROBE_UNREACHABLE;
    if (hdr.msg_type == OCW_MSG_REJECT) return OCA_PROBE_VERSION;
    if (hdr.msg_type != OCW_MSG_WELCOME) return OCA_PROBE_UNREACHABLE;
    if (read_one(l, fb, &hdr, &p, stop) != 0 || hdr.msg_type != OCW_MSG_AUTH_CHALLENGE)
        return OCA_PROBE_UNREACHABLE;
    ocw_auth_challenge ch;
    if (ocw_decode_auth_challenge(&p, &ch) != OCW_OK) return OCA_PROBE_UNREACHABLE;
    int n = 0;
    for (uint8_t i = 0; i < ch.n_sources && n < max; i++) {
        const ocw_auth_source *s = &ch.sources[i];
        if (s->id.len >= sizeof out[n].id || s->label.len >= sizeof out[n].label) continue;
        memcpy(out[n].id, s->id.ptr, s->id.len);          out[n].id[s->id.len] = '\0';
        memcpy(out[n].label, s->label.ptr, s->label.len); out[n].label[s->label.len] = '\0';
        out[n].kind = s->kind;
        n++;
    }
    return n;
}

int oca_net_probe_read(const uint8_t *answer, size_t len, oca_signin_source *out, int max) {
    net_mem m;
    memset(&m, 0, sizeof m);
    if (len && bytes_append(&m.in, &m.in_len, &m.in_cap, answer, len) != 0) return OCA_PROBE_UNREACHABLE;
    net_link l = { NULL, -1, &m, NULL };
    ocw_framebuf fb;
    ocw_framebuf_init(&fb);
    atomic_int stop = 0;
    int rc = probe_answer(&l, &fb, &stop, out, max);
    ocw_framebuf_free(&fb);
    free(m.in);
    free(m.out);
    return rc;
}

int oca_net_probe_ex(const char *workspace, const char *host, int port, const char *published,
                    const unsigned char *trusted_fp, oca_signin_source *out, int max, oca_cert_seen *seen,
                    oca_cancel *cancel) {
    unsigned char pub[OCN_TLS_FINGERPRINT_LEN];
    int have_pub = published && published[0] && oca_wellknown_fingerprint_bytes(published, pub) == 0;
    seen->fp_hex[0] = '\0';
    seen->der_len = 0;
    int fd = dial(host, port);
    if (fd < 0) return OCA_PROBE_UNREACHABLE;
    ocn_tls_client cli;
    ocn_tls_conn conn;
    ocw_framebuf fb;
    if (ocn_tls_client_init_verify(&cli, NULL) != 0 || ocn_tls_conn_init(&conn, &cli.conf, fd) != 0) {
        ocn_closesock(fd);
        return OCA_PROBE_UNREACHABLE;
    }
    ocn_tls_conn_defer_verify(&conn);
    /* No time limit: a server that takes the connection and says nothing is
     * waited for until it answers, hangs up, or the person cancels. */
    net_link plink = { &conn, fd, NULL, cancel };
    {
        char sni[256];
        const char *name = workspace && workspace[0] ? workspace : host;
        if (oca_sni_name(name, sni, sizeof sni)) ocn_tls_conn_set_hostname(&conn, sni);
        else ocn_tls_conn_set_hostname(&conn, host);
    }
    ocw_framebuf_init(&fb);
    atomic_int stop = 0;
    int rc = OCA_PROBE_UNREACHABLE;
    for (;;) {
        ocn_tls_status st = ocn_tls_handshake(&conn);
        if (st == OCN_TLS_OK) break;
        if ((st != OCN_TLS_WANT_READ && st != OCN_TLS_WANT_WRITE) || oca_cancelled(cancel)) goto done;
        link_wait(&plink, st);
    }
    /* A workspace takes the protocol offered in the handshake (PROTOCOL.md
     * §1.1). A server that did not is a web server, which would leave a HELLO
     * unanswered: no workspace is here. */
    const char *proto = ocn_tls_alpn_selected(&conn);
    if (!proto || strcmp(proto, OCW_ALPN_PROTO) != 0) goto done;
    /* The same judgement as the connection that signs in (cert_judge), before
     * anything is asked of anyone: a certificate nobody vouches for is shown to
     * the person to judge, not talked to. */
    if (!ocn_tls_conn_ca_trusted(&conn)) {
        unsigned char fp[OCN_TLS_FINGERPRINT_LEN];
        if (ocn_tls_peer_fingerprint(&conn, fp) != 0) goto done;
        oca_cert_verdict v = oca_net_cert_verdict(0, fp, have_pub ? pub : NULL, trusted_fp, host);
        if (v == OCA_CERT_UNPUBLISHED) { rc = OCA_PROBE_UNPUBLISHED; goto done; }
        if (v != OCA_CERT_TAKEN) {
            const uint8_t *der = NULL; size_t dlen = 0;
            if (ocn_tls_peer_der(&conn, &der, &dlen) != 0) { der = NULL; dlen = 0; }
            cert_seen_fill(seen, fp, der, dlen);
            rc = OCA_PROBE_UNTRUSTED;
            goto done;
        }
    }
    rc = probe_answer(&plink, &fb, &stop, out, max);
done:
    ocw_framebuf_free(&fb);
    ocn_tls_conn_free(&conn);
    ocn_tls_client_free(&cli);
    ocn_closesock(fd);
    return rc;
}

/* The name the certificate must carry: the workspace's domain (its key), sent
 * as SNI; or, for a workspace that is an address, the address -- checked among
 * the certificate's iPAddress names, and never sent (RFC 6066 §3). 1 with the
 * name to send in `sni`, 0 when nothing is sent. */
static int expected_name(const oca_net *n, char *sni, size_t cap) {
    return oca_sni_name(n->ws_key[0] ? n->ws_key : n->host, sni, cap);
}

static void set_expected_name(ocn_tls_conn *conn, const oca_net *n) {
    char sni[256];
    if (expected_name(n, sni, sizeof sni))
        ocn_tls_conn_set_hostname(conn, sni);
    else
        ocn_tls_conn_set_hostname(conn, n->host);
}

/* The certificate a connection was shown: whether a trusted root vouches for
 * it under the workspace's name, its fingerprint (when it could be read), and
 * the certificate itself. */
typedef struct {
    int            ca_trusted, have_fp;
    unsigned char  fp[OCN_TLS_FINGERPRINT_LEN];
    const uint8_t *der;
    size_t         der_len;
} net_peer;

static int peer_of(ocn_tls_conn *conn, net_peer *p) {
    memset(p, 0, sizeof *p);
    p->ca_trusted = ocn_tls_conn_ca_trusted(conn);
    p->have_fp = ocn_tls_peer_fingerprint(conn, p->fp) == 0;
    if (ocn_tls_peer_der(conn, &p->der, &p->der_len) != 0) { p->der = NULL; p->der_len = 0; }
    return 0;
}

/* Is this certificate one to talk to (ARCH-10)? In order:
 *   - a trusted root vouches for it, under the workspace's name: yes (and a
 *     trust the person gave an earlier, self-signed certificate is no longer
 *     needed, and is forgotten -- cert_judge_why's part);
 *   - the workspace published a fingerprint (.well-known, fetched over verified
 *     HTTPS): yes if it is that one, and refused if not, whatever else holds --
 *     the workspace said which certificate is its own;
 *   - the person has said to trust this certificate: yes if it is that one;
 *   - a daemon on this machine (loopback): yes -- nothing sits in that path;
 *   - otherwise refused: changed, if the person trusted another, else untrusted. */
oca_cert_verdict oca_net_cert_verdict(int ca_trusted, const unsigned char fp[32], const unsigned char *published,
                                    const unsigned char *pinned, const char *host) {
    if (ca_trusted) return OCA_CERT_TAKEN;
    if (published) return memcmp(fp, published, OCN_TLS_FINGERPRINT_LEN) == 0 ? OCA_CERT_TAKEN : OCA_CERT_UNPUBLISHED;
    if (pinned && memcmp(fp, pinned, OCN_TLS_FINGERPRINT_LEN) == 0) return OCA_CERT_TAKEN;
    if (host && is_loopback(host)) return OCA_CERT_TAKEN;
    return pinned ? OCA_CERT_CHANGED : OCA_CERT_UNTRUSTED;
}

static void accepted_as(oca_net *n, const net_peer *p) {
    if (!p->have_fp) return;
    ocs_mutex_lock(&n->accept_mu);
    memcpy(n->accepted_fp, p->fp, sizeof p->fp);
    n->accepted_ca = p->ca_trusted;
    n->accepted = 1;
    ocs_mutex_unlock(&n->accept_mu);
}

/* 0 if the certificate is one to talk to; else the RC_ to end the attempt
 * with, the certificate kept for the person to judge where they are asked. */
static int cert_judge_why(oca_net *n, conn_store *cs, const net_peer *p) {
    if (p->ca_trusted) {
        if (cs && cs->have_pin) {
            cs->have_pin = 0;
            if (cs->pins) oca_store_clear_pin(cs->pins, cs->workspace);
        }
        return 0;
    }
    if (!p->have_fp) return RC_LOST;
    switch (oca_net_cert_verdict(0, p->fp, n->have_published_pin ? n->published_pin : NULL,
                                cs && cs->have_pin ? cs->pin : NULL, n->host)) {
    case OCA_CERT_TAKEN:       return 0;
    case OCA_CERT_UNPUBLISHED: return RC_CERT_UNPUBLISHED;
    case OCA_CERT_CHANGED:     cert_seen_fill(&n->seen, p->fp, p->der, p->der_len); return RC_CERT_CHANGED;
    default:                   cert_seen_fill(&n->seen, p->fp, p->der, p->der_len); return RC_CERT_UNTRUSTED;
    }
}

static int cert_judge(oca_net *n, conn_store *cs, const net_peer *p) {
    int rc = cert_judge_why(n, cs, p);
    if (rc == 0) accepted_as(n, p);
    return rc;
}

/* One connection, from dial to drop: what was on run_connection's stack, kept
 * here so that a stepped connection lives from one step to the next. */
enum { CONN_NONE = 0,   /* nothing to clean up */
       CONN_OPEN,       /* dialled (or stepped): a drop is cleaned up */
       CONN_DEVICE,     /* waiting in the device flow, which goes on to AUTH */
       CONN_SERVING };  /* signed in, serving */
typedef struct {
    int            stage;
    int            fd, tls_up;
    ocn_tls_client  cli;
    ocn_tls_conn    tls;
    net_link       link;
    ocw_framebuf    fb;
    xfer_entry     xfer;       /* attachment transfer state, reset at the drop */
    uint16_t       negotiated; /* set from WELCOME; checked on every later frame */
    ocn_wake        wake;
    oca_queue       heldq;
    disp_ctx       ctx;
    /* The session this connection signs in with, the loop's (net_run): what a
     * LOGOUT of this session names (PROTOCOL.md §4.4). */
    const uint8_t  *sess;
    const int      *have_sess;
} net_conn;

/* The network thread's loop, across its connections: the backfill cursors,
 * the outbox, the session token, how the next connection signs in, the backoff,
 * and the store the token and pin are kept in. */
typedef struct {
    hwtab      hw;
    obox       outbox;
    uint8_t    sess[OCW_SESSION_TOKEN_LEN];
    int        have_sess, reconnecting, backoff_ms;
    int        reach_notified;   /* latch so "unreachable" isn't repeated each retry */
    conn_store cs;
    char       workspace[288], legacy[288];
    oca_store  *opened;
} net_run;

/* What the loop does after a connection ends. */
enum { NEXT_STOP = 0,    /* the loop is over */
       NEXT_AGAIN,       /* connect again now */
       NEXT_BROWSER,     /* wait for the browser to come back */
       NEXT_CERT,        /* wait for the person to judge a certificate */
       NEXT_DEVICE,      /* wait, then poll a device code on a new connection */
       NEXT_BACKOFF,     /* back off, then reconnect with the session */
       NEXT_PENDING,     /* stepped: a connection waits in its device flow */
       NEXT_SERVING };   /* stepped: a connection is being served */

/* A connection run on the caller's thread (oca_net_seam_start_stepped): its bytes,
 * the certificate its connections are shown, the name they would send, and
 * where the reconnect loop is between steps. */
struct net_step {
    net_mem       mem;
    int           have_peer;
    net_peer      peer;
    uint8_t       peer_der[OCA_CERT_DER_MAX];
    char          sni[256];
    int           connections;
    int           next;        /* NEXT_*: what the loop does on the next step */
    uint64_t      until;       /* when a wait in `next` is over */
    int           done;
    int           browser_back;
    char          query[8192];
    char          page[4096];
    size_t        page_len;
    net_run       run;
    net_conn      conn;
};

/* What a browser tab handed to a stepped connection was answered with, kept
 * before the listener goes. */
static void step_keep_page(oca_net *n, const oca_loopback *lb) {
    if (n->step) n->step->page_len = oca_loopback_page(lb, n->step->page, sizeof n->step->page);
}

/* The connection's opening, up to the sign-in: dial and TLS (or, stepped,
 * the test's bytes and the certificate it presents), the certificate judged,
 * HELLO -> WELCOME, and the AUTH_CHALLENGE read and answered by the way in
 * chosen. 0 to go on to AUTH; RC_DEVICE to go on to the device flow first;
 * else the RC_ that ends the attempt. */
static int conn_greet(oca_net *n, net_conn *k, int reconnecting, int have_sess, conn_store *cs) {
    int rc = RC_LOST;
    if (n->step) {
        k->fd = -1;
        k->link.mem = &n->step->mem;
        k->link.fd = -1;
        ocw_framebuf_init(&k->fb);
        k->stage = CONN_OPEN;
        n->step->connections++;
        if (!expected_name(n, n->step->sni, sizeof n->step->sni)) n->step->sni[0] = '\0';
        if (n->step->have_peer) {
            int judged = cert_judge(n, cs, &n->step->peer);
            if (judged != 0) return judged;
        }
    } else {
        k->fd = dial(n->host, n->port);
        if (k->fd < 0) return RC_LOST;
        /* Trust (ARCH-10): the certificate is verified as any HTTPS server's is --
         * a trusted root, and the workspace's name -- and judged after the handshake
         * (cert_judge), where the fallback for a daemon that has no such certificate
         * is applied. Multiple clients in one process set up TLS concurrently; safe
         * because the vendored mbedTLS is built with MBEDTLS_THREADING. */
        if (oca_net_tls_open(&k->cli, &k->tls, k->fd) != 0) { ocn_closesock(k->fd); k->fd = -1; return RC_LOST; }
        k->tls_up = 1;
        k->link.tls = &k->tls;
        k->link.fd = k->fd;
        /* Resume the last session if the daemon still takes its ticket: a reconnect
         * then skips the certificate and signature of a full handshake. The ticket
         * came from a connection that passed the same pin check. */
        ocn_tls_conn_resume(&k->tls, &n->resume);
        /* Name the workspace in the handshake (SNI): a shared front door reads it to
         * find the workspace's daemon, without terminating anything. It is the
         * workspace's own domain — its key — even when an SRV record sent this
         * connection elsewhere, and never an address (RFC 6066 §3). It is also the
         * name the certificate must carry. A workspace that is an address has the
         * address checked instead, among the certificate's iPAddress names. */
        set_expected_name(&k->tls, n);
        ocw_framebuf_init(&k->fb);
        k->stage = CONN_OPEN;
        if (do_handshake(&k->tls, k->fd, &n->stop) != 0) {
            ocn_tls_session_free(&n->resume);   /* the next attempt starts from nothing */
            return RC_LOST;
        }
        if (oca_net_judges_peer()) {
            net_peer peer;
            peer_of(&k->tls, &peer);
            int judged = cert_judge(n, cs, &peer);
            if (judged != 0) { ocn_tls_session_free(&n->resume); return judged; }
        }
    }

    /* HELLO -> WELCOME */
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        char label[96];
        device_label(label, sizeof label);
        ocw_hello h = { OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION, ocw_slice_str(label) };
        if (ocw_encode_hello(&w, &h) != OCW_OK || write_all(&k->link, buf, w.len, &n->stop) != 0) goto out;
        ocw_header hdr; ocw_rbuf p;
        if (read_one(&k->link, &k->fb, &hdr, &p, &n->stop) != 0) goto out;
        if (hdr.msg_type == OCW_MSG_REJECT) {
            /* Which way the versions differ is the person's next step (update
             * the app, or wait for the workspace): say the reason sent. */
            ocw_reject rj;
            uint16_t code = ocw_decode_reject(&p, &rj) == OCW_OK ? rj.code : 0;
            const char *why = code ? ocw_error_text(code) : NULL;
            push_err_ex(n->to_ui, OCA_CERR_PROTOCOL, code, why && why[0] ? why : "version rejected");
            rc = RC_VERSION; goto out;
        }
        if (hdr.msg_type != OCW_MSG_WELCOME) goto out;
        /* WELCOME's payload was previously never decoded — the frame's presence
         * was the whole handshake. The chosen version is what every later frame
         * is checked against, so it has to be read. */
        ocw_welcome wel;
        if (ocw_decode_welcome(&p, &wel) != OCW_OK) goto out;
        if (wel.chosen_version != OCW_PROTOCOL_VERSION) {
            /* We send min == max, so the server cannot legitimately choose
             * anything else; if it did, we could not speak what it picked. */
            push_err_ex(n->to_ui, OCA_CERR_PROTOCOL, 0, "server chose a protocol version we did not offer");
            rc = RC_VERSION; goto out;
        }
        k->negotiated = wel.chosen_version;
        push_simple(n->to_ui, OCA_EV_WELCOMED, 0);   /* "Signing in…" from here, not "Connecting…" */
    }

    /* WELCOME is followed by AUTH_CHALLENGE advertising the daemon's methods
     * (PROTOCOL.md §4.1). This skeleton only does local auth, so we read and
     * accept the challenge without inspecting the offered set. */
    {
        ocw_header hdr; ocw_rbuf p;
        if (read_one(&k->link, &k->fb, &hdr, &p, &n->stop) != 0) goto out;
        /* Post-handshake, so the negotiated version applies from here on — the
         * auth exchange is checked like any other frame rather than being a
         * window where the field is ignored. */
        if (hdr.version != k->negotiated) goto out;
        if (hdr.msg_type != OCW_MSG_AUTH_CHALLENGE) goto out;
        ocw_auth_challenge ch;
        if (ocw_decode_auth_challenge(&p, &ch) != OCW_OK) goto out;
        /* What the workspace offers, for the frontend to shape what it asks for
         * (an invitation by address needs a browser source; a token, local). */
        {
            uint32_t kinds = 0;
            /* The browser sources' ids too, one per line: an id that names a
             * provider lets the invite prompt say which one. */
            char ids[OCW_MAX_SOURCES * 65] = "";
            size_t il = 0;
            for (uint8_t i = 0; i < ch.n_sources; i++) {
                const ocw_auth_source *s = &ch.sources[i];
                if (s->kind < 32) kinds |= 1u << s->kind;
                if ((s->kind == OCW_SOURCE_RELAY || s->kind == OCW_SOURCE_OIDC) &&
                    s->id.len && s->id.len <= 64 && il + s->id.len + 1 < sizeof ids) {
                    memcpy(ids + il, s->id.ptr, s->id.len);
                    il += s->id.len;
                    ids[il++] = '\n';
                    ids[il] = '\0';
                }
            }
            oca_ev *se = oca_ev_new(OCA_EV_SIGNIN_SOURCES);
            if (se) {
                se->count = kinds;
                se->body = strdup(ids);
                oca_queue_push(n->to_ui, se);
            }
        }

        /* Which way in. A stored session needs no source. Otherwise the first
         * browser source offered is the way: the daemon builds the URL, the
         * frontend opens it, and this connection ends: nothing is held open
         * while the person is in their browser (AUTH.md §8.1). A password is
         * never sent in a frame (§8.10). */
        int fresh = !(reconnecting && have_sess);
        if (fresh && !n->oidc_token && n->device) {
            int local = 0;
            for (uint8_t i = 0; i < ch.n_sources; i++) if (ch.sources[i].kind == OCW_SOURCE_LOCAL) local = 1;
            if (!local) {
                push_err_ex(n->to_ui, OCA_CERR_AUTH, 0, "this workspace has no accounts of its own to sign in to with a code");
                rc = RC_FATAL; goto out;
            }
            /* The device flow, and then AUTH with its token, on this
             * connection (conn_open). */
            rc = RC_DEVICE; goto out;
        } else if (fresh && !n->oidc_token) {
            /* The source asked for; else the first browser source offered; else
             * local accounts, which sign in on the daemon's own pages (§8.10). */
            const ocw_auth_source *src = NULL;
            for (uint8_t i = 0; i < ch.n_sources && !src && n->signin_pref[0]; i++)
                if (ch.sources[i].id.len == strlen(n->signin_pref) &&
                    memcmp(ch.sources[i].id.ptr, n->signin_pref, ch.sources[i].id.len) == 0)
                    src = &ch.sources[i];
            for (uint8_t i = 0; i < ch.n_sources && !src && !n->signin_pref[0]; i++)
                if (ch.sources[i].kind == OCW_SOURCE_RELAY || ch.sources[i].kind == OCW_SOURCE_OIDC)
                    src = &ch.sources[i];
            for (uint8_t i = 0; i < ch.n_sources && !src && !n->signin_pref[0]; i++)
                if (ch.sources[i].kind == OCW_SOURCE_LOCAL) src = &ch.sources[i];
            if (!src || src->id.len >= sizeof n->source_id) {
                push_err_ex(n->to_ui, OCA_CERR_AUTH, 0, "this workspace doesn't offer that way of signing in");
                rc = RC_FATAL; goto out;
            }
            memcpy(n->source_id, src->id.ptr, src->id.len);
            n->source_id[src->id.len] = '\0';

            signin_forget(n);
            char redirect[160], challenge[OCA_SIGNIN_CHALLENGE_LEN + 1];
            n->loopback = src->kind == OCW_SOURCE_OIDC ? oca_loopback_open_provider(redirect, sizeof redirect)
                                                      : oca_loopback_open(redirect, sizeof redirect);
            if (!n->loopback || oca_signin_verifier(n->verifier, challenge) != 0) {
                signin_forget(n);
                push_err_ex(n->to_ui, OCA_CERR_LOCAL, 0, "could not start a browser sign-in on this computer");
                rc = RC_FATAL; goto out;
            }
            /* A browser leaves this page for the sign-in and comes back to a
             * new one, which resumes with these (signin.web.c); elsewhere
             * there is nothing to keep (signin.native.c). */
            oca_signin_stash(n->source_id, n->verifier);
            uint8_t bb[512]; ocw_wbuf bw; ocw_wbuf_init(&bw, bb, sizeof bb);
            ocw_auth_begin ab = { ocw_slice_str(n->source_id), ocw_slice_str(redirect),
                                 ocw_slice_str(challenge) };
            if (ocw_encode_auth_begin(&bw, OCW_PROTOCOL_VERSION, &ab) != OCW_OK ||
                write_all(&k->link, bb, bw.len, &n->stop) != 0) { signin_forget(n); goto out; }
            if (read_one(&k->link, &k->fb, &hdr, &p, &n->stop) != 0 || hdr.version != k->negotiated) {
                signin_forget(n); goto out;
            }
            if (hdr.msg_type != OCW_MSG_AUTH_REDIRECT) {
                ocw_error er0; uint16_t code = 0;
                if (hdr.msg_type == OCW_MSG_ERROR && ocw_decode_error(&p, &er0) == OCW_OK) code = er0.code;
                signin_forget(n);
                push_err_ex(n->to_ui, OCA_CERR_AUTH, code, auth_error_text(code, 0));
                rc = RC_FATAL; goto out;
            }
            ocw_auth_redirect ar;
            char url[2048];
            if (ocw_decode_auth_redirect(&p, &ar) != OCW_OK || ar.authorize_url.len >= sizeof url) {
                signin_forget(n); rc = RC_FATAL; goto out;
            }
            memcpy(url, ar.authorize_url.ptr, ar.authorize_url.len);
            url[ar.authorize_url.len] = '\0';
            if (url[0] == '/') {
                /* A path on the daemon's own pages: direct, or through the
                 * tunnel, as this connection judged its certificate. An
                 * invitation rides along and opens the sign-up form; a reset's
                 * token opens the page that sets a new password, which goes
                 * on to this sign-in. */
                char path[1200];
                int pw;
                if (n->invite_reset && n->invite && strncmp(url, "/signin?", 8) == 0)
                    pw = snprintf(path, sizeof path, "/account/reset?t=%s&%s", n->invite, url + 8);
                else
                    pw = snprintf(path, sizeof path, "%s%s%s", url, n->invite && n->invite[0] ? "&invite=" : "",
                                  n->invite && n->invite[0] ? n->invite : "");
                if (pw < 0 || (size_t)pw >= sizeof path || page_url(n, n->loopback, path, url, sizeof url) != 0) {
                    signin_forget(n);
                    push_err_ex(n->to_ui, OCA_CERR_LOCAL, 0, "could not start a browser sign-in on this computer");
                    rc = RC_FATAL; goto out;
                }
            }
            if (!url_is_openable(url)) {
                signin_forget(n);
                push_err(n->to_ui, "the server sent a sign-in address this app will not open");
                rc = RC_FATAL; goto out;
            }
            /* Cleared before the address is shown, not when the wait begins: a
             * Cancel pressed the moment the browser opens must not be undone. */
            n->signin_cancel = 0;
            oca_ev *e = oca_ev_new(OCA_EV_AUTH_BROWSER);
            if (e) { e->body = strdup(url); oca_queue_push(n->to_ui, e); }
            rc = RC_BROWSER;
            goto out;
        }
    }
    rc = 0;
out:
    return rc;
}

/* AUTH -> AUTH_OK, what is asked for on every connect, and the serving set up.
 * RC_SERVING once signed in; else the RC_ that ends the attempt. */
static int conn_auth(oca_net *n, net_conn *k, int reconnecting,
                     uint8_t sess[OCW_SESSION_TOKEN_LEN], int *have_sess, hwtab *hw, conn_store *cs) {
    int rc = RC_LOST;
    /* AUTH -> AUTH_OK. A reconnect re-auths silently with the stored session
     * token (OCW_AUTH_SESSION, ARCH-58); the first connect presents what the
     * browser or the device code brought back. The AUTH_OK session token is
     * captured so a later drop can reconnect silently. */
    {
        uint8_t buf[8192]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);   /* room for a token */
        ocw_result er;
        if (n->oidc_token && !(reconnecting && *have_sess)) {
            /* What the browser brought back, with the verifier only this client
             * holds (AUTH.md §8.2). Both are spent here, whatever the answer. */
            ocw_auth a = { OCW_AUTH_OIDC, ocw_slice_str(n->source_id), ocw_slice_str(n->oidc_token),
                          ocw_slice_str(n->verifier), ocw_slice_str(n->oidc_state) };
            er = ocw_encode_auth(&w, OCW_PROTOCOL_VERSION, &a);
            if (er == OCW_OK && write_all(&k->link, buf, w.len, &n->stop) != 0) er = OCW_E_OVERFLOW;
            oca_signin_wipe(buf, sizeof buf);
            signin_forget(n);
            if (er != OCW_OK) goto out;
            w.len = 0;
        } else if (reconnecting && *have_sess) {
            ocw_auth a = { OCW_AUTH_SESSION, { NULL, 0 }, { sess, OCW_SESSION_TOKEN_LEN }, { NULL, 0 }, { NULL, 0 } };
            er = ocw_encode_auth(&w, OCW_PROTOCOL_VERSION, &a);
        } else {
            goto out;   /* nothing to present: the branches above started a sign-in */
        }
        if (er != OCW_OK || (w.len && write_all(&k->link, buf, w.len, &n->stop) != 0)) goto out;
        ocw_header hdr; ocw_rbuf p;
        if (read_one(&k->link, &k->fb, &hdr, &p, &n->stop) != 0) goto out;
        if (hdr.version != k->negotiated) goto out;
        if (hdr.msg_type != OCW_MSG_AUTH_OK) {
            /* Bad password, a refused identity, or an expired/revoked session on
             * reconnect — either way there is nothing to silently retry. */
            ocw_error er0; uint16_t code = 0;
            if (hdr.msg_type == OCW_MSG_ERROR && ocw_decode_error(&p, &er0) == OCW_OK) code = er0.code;
            /* Not a refusal of the person: the server's version changed under
             * the connection. Said so, and connected again, the session kept. */
            if (code == OCW_ERR_VERSION_MISMATCH) {
                push_err_ex(n->to_ui, OCA_CERR_PROTOCOL, code, ocw_error_text(code));
                rc = RC_LOST; goto out;
            }
            const char *why = auth_error_text(code, reconnecting);
            push_err_ex(n->to_ui, OCA_CERR_AUTH, code, why);
            signin_answer(n, OCA_LOOPBACK_REFUSED, why);   /* the browser hears it too */
            rc = RC_FATAL; goto out;
        }
        ocw_auth_ok ok;
        ocw_decode_auth_ok(&p, &ok);
        if (ok.session_token.len == OCW_SESSION_TOKEN_LEN) {   /* fresh token (first auth) */
            memcpy(sess, ok.session_token.ptr, OCW_SESSION_TOKEN_LEN);
            *have_sess = 1;
            if (cs && cs->store &&   /* persist it so a relaunch reconnects silently */
                !oca_store_save_session(cs->store, cs->workspace, sess, ok.session_expiry, "") && !n->keyring_refused_told) {
                n->keyring_refused_told = 1;
                push_simple(n->to_ui, OCA_EV_KEYRING_REFUSED, 0);
            }
        }
        push_simple(n->to_ui, OCA_EV_CONNECTED, ok.user_id);
        push_simple(n->to_ui, OCA_EV_AUTH_OK, ok.user_id);
        signin_answer(n, OCA_LOOPBACK_SIGNED_IN, NULL);   /* the browser hears it once the app has it */
        n->pp.me = ok.user_id;
        oca_callsig_authed(&n->calls, oca_model_now_ms());   /* a call to get back into is rejoined */
        oca_pdm_authed(&n->pdm, ok.user_id, cs ? cs->store : NULL, cs ? cs->workspace : NULL);

        /* Refresh the stored UTC offset on every connect (ARCH-103). It was only
         * ever written as a field on SET_SCHEDULE, so it was captured when the
         * user last edited their quiet hours and never again — and the offset is
         * exactly the thing that moves without the schedule changing, when the
         * user travels or a daylight-saving boundary passes. Sent here, from the
         * core, so every frontend gets it rather than each remembering to. */
        {
            uint8_t tb[16]; ocw_wbuf tw; ocw_wbuf_init(&tw, tb, sizeof tb);
            ocw_set_tz_offset tz = { (int16_t)ocs_utc_offset_min() };
            if (ocw_encode_set_tz_offset(&tw, k->negotiated, &tz) == OCW_OK)
                (void)write_all(&k->link, tb, tw.len, &n->stop);
        }
        /* A voice change the last connection did not finish: ask for my
         * profile again, and the answer carries it through (prof_pending). */
        if (n->pp.on) {
            uint8_t gb[24]; ocw_wbuf gw; ocw_wbuf_init(&gw, gb, sizeof gb);
            ocw_get_profile gp = { 0 };
            if (ocw_encode_get_profile(&gw, k->negotiated, &gp) == OCW_OK)
                (void)write_all(&k->link, gb, gw.len, &n->stop);
        }

        /* Whether I share my read receipts (REQ-090), for the settings. */
        {
            uint8_t rb[16]; ocw_wbuf rw; ocw_wbuf_init(&rw, rb, sizeof rb);
            ocw_read_receipts rr = { OCW_RECEIPTS_ASK };
            if (ocw_encode_read_receipts(&rw, k->negotiated, &rr) == OCW_OK)
                (void)write_all(&k->link, rb, rw.len, &n->stop);
        }

        /* Ask for the channel list + the roster so the model can populate the
         * sidebar and resolve user names (for DMs, mentions). */
        uint8_t lb[16]; ocw_wbuf lw; ocw_wbuf_init(&lw, lb, sizeof lb);
        if (ocw_encode_list_channels(&lw, OCW_PROTOCOL_VERSION) == OCW_OK)
            (void)write_all(&k->link, lb, lw.len, &n->stop);
        ocw_wbuf_init(&lw, lb, sizeof lb);
        if (ocw_encode_list_users(&lw, OCW_PROTOCOL_VERSION) == OCW_OK)
            (void)write_all(&k->link, lb, lw.len, &n->stop);
        /* The workspace's groups (REQ-307) follow the user list unasked. */
        /* And this user's drafts (REQ-223). On connect, not on demand: the
         * sidebar marks conversations holding one, so the answer has to be
         * there before anything is drawn — and it is a small list. */
        ocw_wbuf_init(&lw, lb, sizeof lb);
        if (ocw_encode_list_drafts(&lw, OCW_PROTOCOL_VERSION) == OCW_OK)
            (void)write_all(&k->link, lb, lw.len, &n->stop);
        /* And my file folders (REQ-143): the Files view's column starts with them. */
        ocw_wbuf_init(&lw, lb, sizeof lb);
        if (ocw_encode_list_file_folders(&lw, OCW_PROTOCOL_VERSION) == OCW_OK)
            (void)write_all(&k->link, lb, lw.len, &n->stop);
        /* And anything waiting to be sent (REQ-224): the pane counts them and
         * a failure needs surfacing whether or not anyone opens it. */
        ocw_wbuf_init(&lw, lb, sizeof lb);
        if (ocw_encode_list_scheduled(&lw, OCW_PROTOCOL_VERSION) == OCW_OK)
            (void)write_all(&k->link, lb, lw.len, &n->stop);

        /* On a reconnect, recover anything missed while offline: backfill each
         * known channel from its last-seen message id (REQ-101). Replays dedup on
         * the model's high-water mark. */
        /* A cold start (nothing seen yet) sends a CURSORLESS backfill: the daemon
         * then resumes every member channel from that user's server-side read
         * position (REQ-090), which is what lets the client keep no local
         * history at all (ARCH-88). This is the FIRST connect as much as a
         * reconnect — a client with no stored state has no cursor either way.
         * Once a high-water table exists we send it, so a mid-session reconnect
         * fetches only the gap. */
        if (hw->n == 0) {
            uint8_t bb[64]; ocw_wbuf bw; ocw_wbuf_init(&bw, bb, sizeof bb);
            ocw_backfill_request req = { 0, NULL };
            if (ocw_encode_backfill_request(&bw, OCW_PROTOCOL_VERSION, &req) == OCW_OK)
                (void)write_all(&k->link, bb, bw.len, &n->stop);
        }
        if (reconnecting && hw->n > 0) {
            ocw_cursor *curs = malloc(hw->n * sizeof *curs);
            if (curs) {
                for (size_t i = 0; i < hw->n; i++) {
                    curs[i].channel_id = hw->v[i].channel_id;
                    curs[i].after_message_id = hw->v[i].high_water;
                }
                /* As many requests as it takes: the daemon reads the first
                 * OCW_BACKFILL_CURSORS_MAX of one, and a person in more channels
                 * than that caught up on none of the rest. */
                for (size_t at = 0; at < hw->n; at += OCW_BACKFILL_CURSORS_MAX) {
                    size_t k_n = hw->n - at < OCW_BACKFILL_CURSORS_MAX ? hw->n - at : OCW_BACKFILL_CURSORS_MAX;
                    static uint8_t bb[OCW_MAX_FRAME_SIZE]; ocw_wbuf bw; ocw_wbuf_init(&bw, bb, sizeof bb);
                    ocw_backfill_request req = { (uint16_t)k_n, curs + at };
                    if (ocw_encode_backfill_request(&bw, OCW_PROTOCOL_VERSION, &req) == OCW_OK)
                        (void)write_all(&k->link, bb, bw.len, &n->stop);
                }
                free(curs);
            }
        }

        /* Flush the offline outbox (REQ-102): resend anything composed while
         * disconnected earlier in this process, reusing each idem so the daemon
         * dedups a partial delivery. */
        if (cs && cs->obox) {
            for (size_t i = 0; i < cs->obox->n; i++)
                obox_write(&k->link, &n->stop, cs->obox->v[i]);
        }
    }

    /* Serve: interleave reading server frames with sending queued user actions.
     * An in-flight attachment transfer (upload/download) is driven by both. */
    oca_queue_init(&k->heldq);
    disp_ctx ctx = { n->to_ui, &k->link, &n->stop, &k->xfer, hw,
                     cs ? cs->store : NULL, cs ? cs->obox : NULL,
                     cs ? cs->workspace : NULL, n->client_type, k->negotiated, &n->xq, &n->stt,
                     &n->calls, n->host, cs ? cs->workspace : NULL, n->ws_key[0] ? n->ws_key : NULL,
                     &k->heldq, 0, 0, &n->pdm, &n->pp };
    k->ctx = ctx;
    k->stage = CONN_SERVING;
    /* Call media on the connection (PROTOCOL.md §5.17) is queued by the call
     * engine's threads, which wake this one to write it rather than leave it
     * for the next 50 ms poll. Without a wake it still goes, at that pace; a
     * stepped connection writes it on its next step. */
    if (!n->step && ocn_wake_open(&k->wake) == 0) oca_callsig_set_wake(&n->calls, net_wake, &k->wake);
    return RC_SERVING;
out:
    return rc;
}

/* The connection's opening, from dial to serving, resumed where it waits when
 * a stepped connection's device flow is not due yet (RC_PENDING). */
static int conn_open(oca_net *n, net_conn *k, int reconnecting,
                     uint8_t sess[OCW_SESSION_TOKEN_LEN], int *have_sess, hwtab *hw, conn_store *cs) {
    k->sess = sess;
    k->have_sess = have_sess;
    if (k->stage != CONN_DEVICE) {
        int rc = conn_greet(n, k, reconnecting, *have_sess, cs);
        if (rc == RC_DEVICE) k->stage = CONN_DEVICE;
        else if (rc != 0) return rc;
    }
    if (k->stage == CONN_DEVICE) {
        int dr = device_flow(n, &k->link, &k->fb, k->negotiated);
        if (dr == RC_PENDING) return RC_PENDING;
        k->stage = CONN_OPEN;
        if (dr != 0) return dr;
        /* ...and on to AUTH, with the token, on this connection. */
    }
    return conn_auth(n, k, reconnecting, sess, have_sess, hw, cs);
}

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
static void net_rests(oca_net *n, uint64_t until) {
    atomic_store(&n->rests_until, until);
    atomic_store(&n->rests, 1);
}
static void net_works(oca_net *n) { atomic_store(&n->rests, 0); }
/* Told only once what a finished one had for the UI is in its queue. */
static void net_xfers(oca_net *n, const xfer_entry *x) {
    /* One held is at rest once all it sent is answered, and those behind it wait for it. */
    int held = upload_held(x) && x->next_seq == x->acked_seq;
    atomic_store(&n->xfers, (int)(n->xq.n_sent + (held ? 0 : n->xq.n + (n->xq.active ? 1 : 0))));
}
int oca_net_transfers_harness(oca_net *n) { return n ? atomic_load(&n->xfers) : 0; }

int oca_net_idle_harness(oca_net *n) {
    if (!n || atomic_load(&n->ended)) return 1;
    if (!atomic_load(&n->rests)) return 0;
    return !n->reconnect_now && !atomic_load(&n->trust_pending) && !n->signin_cancel &&
           oca_model_now_ms() < atomic_load(&n->rests_until);
}
#else
static void net_rests(oca_net *n, uint64_t until) { (void)n; (void)until; }
static void net_works(oca_net *n) { (void)n; }
static void net_xfers(oca_net *n, const xfer_entry *x) { (void)n; (void)x; }
#endif

/* One turn of a served connection: media, timers, the frontend's commands, the
 * transfer queue, and what the daemon sent. A connection's own thread waits up
 * to 50 ms for the daemon; a stepped connection reads what the test fed it and
 * returns. RC_SERVING to go on, RC_STOP (quit, logout) or RC_LOST (dropped). */
static int conn_turn(oca_net *n, net_conn *k, conn_store *cs, hwtab *hw) {
    /* Media first in each turn, ahead of an upload's chunks or a voice
     * segment: it is the one thing here that is late if it waits. */
    oca_callsig_pump(&n->calls, ctx_write, &k->ctx);
    oca_callsig_tick(&n->calls, oca_model_now_ms(), ctx_write, &k->ctx, n->to_ui);
    oca_pdm_tick(&n->pdm, oca_model_now_ms(), ctx_write, &k->ctx, n->to_ui);
    oca_cmd *c;
    while ((c = oca_queue_try_pop(n->from_ui)) != NULL) {
        if (c->type == OCA_CMD_QUIT) {
            /* Going on purpose: out of any call now, so the daemon holds no
             * seat for a rejoin that will not come. */
            oca_callsig_quit(&n->calls, ctx_write, &k->ctx, n->to_ui);
            oca_pdm_quit(&n->pdm, ctx_write, &k->ctx);   /* and out of every private DM */
            n->bye_said = 1;
            oca_cmd_free(c); return RC_STOP;
        }
        if (c->type >= OCA_CMD_PDM_OPEN && c->type <= OCA_CMD_PDM_TRUST) {
            oca_pdm_command(&n->pdm, c, ctx_write, &k->ctx, n->to_ui);
            oca_cmd_free(c);
            continue;
        }
        /* An encrypted DM (PRIVATE-DM.md): what is said is sealed here, and
         * nothing that would carry its text in the clear leaves (a draft, a
         * scheduled message); nothing is quoted out of it either. */
        if (c->type == OCA_CMD_SEND && oca_pdm_is_e2e(&n->pdm, c->src_channel)) c->src_channel = c->src_message = 0;
        if (oca_pdm_is_e2e(&n->pdm, c->channel_id)) {
            if ((c->type == OCA_CMD_SEND || c->type == OCA_CMD_REPLY || c->type == OCA_CMD_EDIT) && c->body) {
                char *sealed = oca_pdm_seal(&n->pdm, c->channel_id, c->body);
                ocx_e2e_wipe(c->body, strlen(c->body));
                free(c->body);
                c->body = sealed;
                c->sealed = 1;
                c->src_channel = c->src_message = 0;
                if (!sealed) {
                    push_err_ex(n->to_ui, OCA_CERR_PDM_CLOSED, 0, "This encrypted conversation is not open on this device.");
                    oca_cmd_free(c);
                    continue;
                }
            } else if (c->type == OCA_CMD_SET_DRAFT || c->type == OCA_CMD_SCHEDULE ||
                       c->type == OCA_CMD_POST_POLL) {
                /* A poll's question and options would go in the clear. */
                oca_cmd_free(c);
                continue;
            }
        }
        if (c->type >= OCA_CMD_CALL_JOIN && c->type <= OCA_CMD_CALL_DELETE) {
            (void)oca_callsig_command(&n->calls, c, cs ? cs->store : NULL, cs ? cs->workspace : NULL,
                                     ctx_write, &k->ctx, n->to_ui);
            oca_cmd_free(c);
            continue;
        }
        if (c->type == OCA_CMD_BACKFILL) {
            /* Replay history for one channel from the last id we already hold
             * (cached-history cursor, ARCH-45/46) — 0 the first time. Replies
             * arrive as BROADCASTs that dispatch() turns into OCA_EV_MESSAGE,
             * dedup'd by the model's high-water mark; BACKFILL_DONE is ignored. */
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_cursor cur = { c->channel_id, hwtab_get(hw, c->channel_id) };
            ocw_backfill_request req = { 1, &cur };
            if (ocw_encode_backfill_request(&w, OCW_PROTOCOL_VERSION, &req) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_HISTORY) {
            /* Older messages, so nothing here touches the high-water mark:
             * hw tracks the NEWEST id seen and a backwards page is all
             * below it. The model dedups by id either way. */
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_history_request hr = { c->channel_id, c->message_id, 0 };
            if (ocw_encode_history_request(&w, OCW_PROTOCOL_VERSION, &hr) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if ((c->type == OCA_CMD_SEND || c->type == OCA_CMD_REPLY || c->type == OCA_CMD_POST_POLL) && c->body) {
            /* Kept in the outbox (REQ-102): a drop before the SEND_ACK leaves
             * it there to be resent, deduped by the idem. */
            gen_idem(c->idem);
            if (c->type == OCA_CMD_SEND && !c->channel_id) c->channel_id = 1;
            obox_write(&k->link, &n->stop, c);
            if (k->ctx.obox && obox_add(k->ctx.obox, c)) continue;   /* owned by the outbox now */
        }
        if (c->type == OCA_CMD_REACT && c->body) {
            uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_react rc = { c->channel_id, c->message_id, ocw_slice_str(c->body), c->op };
            if (ocw_encode_react(&w, OCW_PROTOCOL_VERSION, &rc) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_EDIT && c->body) {
            uint8_t buf[OCW_MAX_FRAME_SIZE]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_edit ed = { c->channel_id, c->message_id, ocw_slice_str(c->body) };
            if (ocw_encode_edit(&w, OCW_PROTOCOL_VERSION, &ed) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_DELETE) {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_delete dl = { c->channel_id, c->message_id };
            if (ocw_encode_delete(&w, OCW_PROTOCOL_VERSION, &dl) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_TYPING) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_typing ty = { c->channel_id, c->message_id };   /* message_id: the thread root */
            if (ocw_encode_typing(&w, OCW_PROTOCOL_VERSION, &ty) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_OPEN_THREAD) {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_list_thread lt = { c->channel_id, c->message_id };
            if (ocw_encode_list_thread(&w, OCW_PROTOCOL_VERSION, &lt) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SEARCH && c->body) {
            /* Parse HERE, in the core, with the shared parser: the wire
             * carries predicates, not a grammar, so the daemon never has to agree
             * with us about what "from:" means — and the TUI gets the same
             * behaviour for free because it calls the same function. */
            oct_searchq sq;
            oct_searchq_parse(c->body, &sq);
            /* Dates are resolved to epoch-ms HERE too, because only the client
             * knows the user's timezone; "after:2026-01-01" means local midnight. */
            uint64_t after_ms = 0, before_ms = 0;
            if (sq.after[0])  after_ms  = oct_day_start_ms(sq.after);
            if (sq.before[0]) before_ms = oct_day_end_ms(sq.before);
            uint8_t buf[768]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_search s;
            memset(&s, 0, sizeof s);
            s.query      = ocw_slice_str(sq.text);
            s.limit      = 50;
            s.before_id  = c->message_id;          /* paging cursor */
            s.from_name  = ocw_slice_str(sq.from);
            s.in_channel = ocw_slice_str(sq.in);
            s.has_mask   = (uint8_t)sq.has;
            s.after_ms   = after_ms;
            s.before_ms  = before_ms;
            s.sort        = c->op;                  /* OCW_SEARCH_* */
            s.cursor_rank = c->rank;
            s.channel_id  = sq.in[0] ? 0 : c->channel_id;   /* one conversation; a typed in: wins (53) */
            if (ocw_encode_search(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_CREATE_SEARCH_CHANNEL && c->body2) {
            uint8_t buf[OCW_SEARCH_QUERY_MAX + 256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_create_search_channel sc = { ocw_slice_str(c->body ? c->body : ""), ocw_slice_str(c->body2), c->op };
            if (ocw_encode_create_search_channel(&w, OCW_PROTOCOL_VERSION, &sc) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_SEARCH_QUERY && c->body) {
            uint8_t buf[OCW_SEARCH_QUERY_MAX + 64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_search_query sq = { c->channel_id, ocw_slice_str(c->body) };
            if (ocw_encode_set_search_query(&w, OCW_PROTOCOL_VERSION, &sq) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_CREATE_CHANNEL && c->body) {
            uint8_t buf[128 + OCW_MAX_CHANNEL_NAME + OCW_MAX_TOPIC + OCW_MAX_DESCRIPTION]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_create_channel cc = { ocw_slice_str(c->body), c->op, ocw_slice_str(c->body2 ? c->body2 : ""),
                                      ocw_slice_str(c->body3 ? c->body3 : "") };
            if (ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cc) == OCW_OK) {
                obox *o = k->ctx.obox;
                if (o) {
                    if (o->n_making == OBOX_MAKING) made(o, n->to_ui, 0, 0, 0);
                    snprintf(o->making[o->n_making++], sizeof o->making[0], "%s", c->body);
                }
                (void)write_all(&k->link, buf, w.len, &n->stop);
            }
        }
        if (c->type == OCA_CMD_CHANNEL_VISITED) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_channel_ref cr = { c->channel_id };
            if (ocw_encode_channel_visited(&w, OCW_PROTOCOL_VERSION, &cr) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_MESSAGE_VERSIONS) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_get_message_versions g = { c->channel_id, c->message_id };
            if (ocw_encode_get_message_versions(&w, OCW_PROTOCOL_VERSION, &g) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_REMINDER) {
            uint8_t buf[OCW_REMINDER_TEXT_MAX + 128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_reminder sr = { c->message_id, (uint8_t)c->op, c->uids[0], c->channel_id, c->parent_id,
                                    c->start_ms, c->scope, ocw_slice_str(c->body ? c->body : "") };
            if (ocw_encode_set_reminder(&w, OCW_PROTOCOL_VERSION, &sr) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_DELETED_FILES || c->type == OCA_CMD_RESTORE_FILE) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_restore_file rf = { c->message_id };
            ocw_result rr = c->type == OCA_CMD_RESTORE_FILE ? ocw_encode_restore_file(&w, OCW_PROTOCOL_VERSION, &rf)
                                                            : ocw_encode_list_deleted_files(&w, OCW_PROTOCOL_VERSION);
            if (rr == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_LINKIFIER) {
            uint8_t buf[OCT_RE_PATTERN_MAX + OCT_LINKIFY_TEMPLATE_MAX + 64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_linkifier sl = { c->message_id, (uint8_t)c->op, c->uses,
                                     ocw_slice_str(c->body ? c->body : ""), ocw_slice_str(c->body2 ? c->body2 : "") };
            if (ocw_encode_set_linkifier(&w, OCW_PROTOCOL_VERSION, &sl) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_JOIN_CHANNEL || c->type == OCA_CMD_LEAVE_CHANNEL) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_channel_ref cr = { c->channel_id };
            ocw_result rr = (c->type == OCA_CMD_JOIN_CHANNEL)
                ? ocw_encode_join_channel(&w, OCW_PROTOCOL_VERSION, &cr)
                : ocw_encode_leave_channel(&w, OCW_PROTOCOL_VERSION, &cr);
            if (rr == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_AUDIT_QUERY) {
            uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            /* message_id = before_ms; op, channel_id and body the filter */
            ocw_audit_query aq = { c->message_id, 50, (uint8_t)c->op, c->channel_id,
                                  ocw_slice_str(c->body ? c->body : "") };
            if (ocw_encode_audit_query(&w, OCW_PROTOCOL_VERSION, &aq) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_RESTORE) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_restore rs = { c->channel_id, c->message_id };
            if (ocw_encode_restore(&w, OCW_PROTOCOL_VERSION, &rs) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SRVALERTS_LIST) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_alerts_list(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SRVALERT_ACK) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_alert_ack ak = { c->message_id };
            if (ocw_encode_alert_ack(&w, OCW_PROTOCOL_VERSION, &ak) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_STORAGE_STATUS) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_storage_status_req(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_USAGE) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_usage_req ur = { c->usage_days };
            if (ocw_encode_usage_req(&w, OCW_PROTOCOL_VERSION, &ur) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_CHANNELS) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_list_channels(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_USERS) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_list_users(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_PRESENCE) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_presence sp = { c->op };
            if (ocw_encode_set_presence(&w, OCW_PROTOCOL_VERSION, &sp) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_ALT_TEXT) {
            uint8_t buf[64 + OCW_ALT_TEXT_MAX]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_alt_text sa = { c->message_id, ocw_slice_str(c->body ? c->body : "") };
            if (ocw_encode_set_alt_text(&w, OCW_PROTOCOL_VERSION, &sa) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_BOOKMARK) {
            uint8_t buf[64 + OCW_MAX_BOOKMARK_TITLE + OCW_MAX_BOOKMARK_ADDRESS + 8]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_result rc = OCW_E_MALFORMED;
            if (c->op == 0) { ocw_list_bookmarks m = { c->channel_id }; rc = ocw_encode_list_bookmarks(&w, OCW_PROTOCOL_VERSION, &m); }
            else if (c->op == 1) {
                ocw_set_bookmark m = { c->channel_id, c->message_id, ocw_slice_str(c->body ? c->body : ""),
                                       ocw_slice_str(c->body2 ? c->body2 : ""), c->bm_as_tab };
                rc = ocw_encode_set_bookmark(&w, OCW_PROTOCOL_VERSION, &m);
            } else if (c->op == 2) { ocw_remove_bookmark m = { c->channel_id, c->message_id }; rc = ocw_encode_remove_bookmark(&w, OCW_PROTOCOL_VERSION, &m); }
            else { ocw_move_bookmark m = { c->channel_id, c->message_id, c->bm_position }; rc = ocw_encode_move_bookmark(&w, OCW_PROTOCOL_VERSION, &m); }
            if (rc == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_CHANNEL_FEED) {
            uint8_t buf[64 + OCW_FEED_URL_MAX + 8]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_result rc;
            if (c->op == 0) { ocw_list_channel_feeds m = { c->channel_id }; rc = ocw_encode_list_channel_feeds(&w, OCW_PROTOCOL_VERSION, &m); }
            else {
                ocw_set_channel_feed m = { c->op == 1 ? OCW_FEED_ADD : OCW_FEED_REMOVE, c->channel_id, c->message_id,
                                           ocw_slice_str(c->op == 1 && c->body ? c->body : "") };
                rc = ocw_encode_set_channel_feed(&w, OCW_PROTOCOL_VERSION, &m);
            }
            if (rc == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_DMCONV) {
            uint8_t buf[64 + OCW_MAX_CHANNEL_NAME]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_result rc = OCW_E_MALFORMED;
            if (c->op == 0) { ocw_propose_dm_conversion m = { c->channel_id, ocw_slice_str(c->body ? c->body : "") };
                              rc = ocw_encode_propose_dm_conversion(&w, OCW_PROTOCOL_VERSION, &m); }
            else if (c->op == 3) rc = ocw_encode_withdraw_dm_conversion(&w, OCW_PROTOCOL_VERSION, c->channel_id);
            else { ocw_answer_dm_conversion m = { c->channel_id, (uint8_t)(c->op == 1) };
                   rc = ocw_encode_answer_dm_conversion(&w, OCW_PROTOCOL_VERSION, &m); }
            if (rc == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_PIN) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_pin pn = { c->channel_id, c->message_id, c->op };
            if (ocw_encode_pin(&w, OCW_PROTOCOL_VERSION, &pn) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_PINS) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_list_pins lp = { c->channel_id };
            if (ocw_encode_list_pins(&w, OCW_PROTOCOL_VERSION, &lp) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_UPDATE_CHANNEL) {
            uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_update_channel uc = { c->channel_id, c->op,
                                     ocw_slice_str(c->body ? c->body : "") };
            if (ocw_encode_update_channel(&w, OCW_PROTOCOL_VERSION, &uc) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_HISTORY_AROUND) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_history_around ha = { c->channel_id, c->message_id, (uint16_t)c->op };
            if (ocw_encode_history_around(&w, OCW_PROTOCOL_VERSION, &ha) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_FIND_AT_TIME) {
            uint8_t buf[40]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_find_at_time fa = { c->channel_id, c->message_id, c->server_time };
            if (ocw_encode_find_at_time(&w, OCW_PROTOCOL_VERSION, &fa) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SAVE_ITEM) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_save_item si = { c->message_id, c->op, c->op ? c->server_time : 0 };
            if (ocw_encode_save_item(&w, OCW_PROTOCOL_VERSION, &si) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_TODO) {
            uint8_t buf[64 + OCW_TODO_TEXT_MAX]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_todo st = { c->op, c->message_id, ocw_slice_str(c->body ? c->body : ""), c->server_time, c->remind_at };
            if (ocw_encode_set_todo(&w, OCW_PROTOCOL_VERSION, &st) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_COLLAPSED) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_collapsed sc = { c->message_id, c->op };
            if (ocw_encode_set_collapsed(&w, OCW_PROTOCOL_VERSION, &sc) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_MOVE_MESSAGE) {
            uint8_t buf[48]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_move_message mm = { c->message_id, c->channel_id, c->parent_id, c->op };
            if (ocw_encode_move_message(&w, OCW_PROTOCOL_VERSION, &mm) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_SAVED) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_list_saved(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_ACTIVITY) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_list_activity(&w, OCW_PROTOCOL_VERSION, c->op) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_MEMBERS) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_list_members lm = { c->channel_id };
            if (ocw_encode_list_members(&w, OCW_PROTOCOL_VERSION, &lm) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_FILE_FOLDER) {
            uint8_t buf[160]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_file_folder sf = { c->folder_op, c->folder_id, ocw_slice_str(c->body ? c->body : ""), c->folder_position };
            if (ocw_encode_set_file_folder(&w, OCW_PROTOCOL_VERSION, &sf) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SIDEBAR_SUGGESTIONS) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_get_sidebar_suggestions(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_FILE_ACCESS) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_file_access fa = { c->message_id };
            if (ocw_encode_file_access(&w, OCW_PROTOCOL_VERSION, &fa) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_FILE_FOLDER_ITEM) {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_file_folder_item fi = { c->folder_op, c->folder_id, c->message_id };
            if (ocw_encode_file_folder_item(&w, OCW_PROTOCOL_VERSION, &fi) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_FILES) {
            uint8_t buf[64 + OCW_MAX_FILE_SEARCH]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_list_files lf = { c->channel_id, c->server_time, c->message_id, ocw_slice_str(c->body ? c->body : ""), c->folder_id, c->files_uploader };
            if (ocw_encode_list_files(&w, OCW_PROTOCOL_VERSION, &lf) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_VOTE) {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_vote v;
            memset(&v, 0, sizeof v);
            v.channel_id = c->channel_id;
            v.message_id = c->message_id;
            v.count = c->n_poll_picks > OCW_POLL_MAX_OPTIONS ? OCW_POLL_MAX_OPTIONS : c->n_poll_picks;
            memcpy(v.picks, c->poll_picks, v.count);
            if (ocw_encode_vote(&w, OCW_PROTOCOL_VERSION, &v) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_TODO_ADD || c->type == OCA_CMD_TODO_MARK || c->type == OCA_CMD_TODO_RENAME) {
            uint8_t buf[OCW_TODO_NAME_MAX + OCW_TODO_DESC_MAX + 64];
            ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_result er;
            if (c->type == OCA_CMD_TODO_ADD) {
                ocw_todo_add ta = { c->channel_id, c->message_id, ocw_slice_str(c->body ? c->body : ""),
                                   ocw_slice_str(c->body2 ? c->body2 : "") };
                er = ocw_encode_todo_add(&w, OCW_PROTOCOL_VERSION, &ta);
            } else if (c->type == OCA_CMD_TODO_MARK) {
                ocw_todo_mark tm = { c->channel_id, c->message_id, c->uses, c->op ? 1 : 0 };
                er = ocw_encode_todo_mark(&w, OCW_PROTOCOL_VERSION, &tm);
            } else {
                ocw_todo_rename tr = { c->channel_id, c->message_id, ocw_slice_str(c->body ? c->body : "") };
                er = ocw_encode_todo_rename(&w, OCW_PROTOCOL_VERSION, &tr);
            }
            if (er == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_EDIT_POLL) {
            uint8_t *buf = malloc(OCW_MAX_FRAME_SIZE);
            if (buf) {
                ocw_wbuf w; ocw_wbuf_init(&w, buf, OCW_MAX_FRAME_SIZE);
                ocw_edit_poll ep;
                memset(&ep, 0, sizeof ep);
                ep.channel_id = c->channel_id;
                ep.message_id = c->message_id;
                ep.flags = c->poll_flags;
                ep.close_at_ms = c->poll_close_at_ms;
                ep.n_options = c->n_poll_opts > OCW_POLL_MAX_OPTIONS ? OCW_POLL_MAX_OPTIONS : c->n_poll_opts;
                for (uint8_t i = 0; i < ep.n_options; i++) ep.options[i] = ocw_slice_str(c->poll_opts[i]);
                if (ocw_encode_edit_poll(&w, OCW_PROTOCOL_VERSION, &ep) == OCW_OK)
                    (void)write_all(&k->link, buf, w.len, &n->stop);
                free(buf);
            }
        }
        if (c->type == OCA_CMD_LIST_POLL_VOTERS) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_list_poll_voters lv = { c->channel_id, c->message_id };
            if (ocw_encode_list_poll_voters(&w, OCW_PROTOCOL_VERSION, &lv) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_REACTIONS) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_list_reactions lr = { c->channel_id, c->message_id };
            if (ocw_encode_list_reactions(&w, OCW_PROTOCOL_VERSION, &lr) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_NOTIFY_PREF) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_notify_pref sp = { c->channel_id, c->op };   /* op = level */
            if (ocw_encode_set_notify_pref(&w, OCW_PROTOCOL_VERSION, &sp) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_MAIL_ADDRESS || c->type == OCA_CMD_OPEN_EMAIL) {
            uint8_t buf[OCW_MAIL_ALLOW_MAX + 64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_slice text = ocw_slice_str(c->body ? c->body : "");
            ocw_mail_address ma = { c->op, c->channel_id, c->mail_policy, text };
            if ((c->type == OCA_CMD_OPEN_EMAIL ? ocw_encode_open_email_conversation(&w, OCW_PROTOCOL_VERSION, text) : ocw_encode_mail_address(&w, OCW_PROTOCOL_VERSION, &ma)) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_EMAIL_PREFS) {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_set_email_prefs(&w, OCW_PROTOCOL_VERSION, &c->email) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_RECAP_SET) {
            uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_recap rc; memset(&rc, 0, sizeof rc);
            rc.time_min = c->recap_time; rc.days = c->recap_days; rc.tz_offset_min = c->tz_offset_min; rc.count = c->recap_n;
            for (uint8_t i = 0; i < c->recap_n; i++) rc.channels[i] = c->recap_ch[i];
            if (ocw_encode_recap(&w, OCW_PROTOCOL_VERSION, OCW_MSG_RECAP_SET, &rc) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_SCHEDULE) {
            uint8_t buf[96]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_schedule sc = { c->sched_mode, c->tz_offset_min, c->sched_start_min,
                               c->sched_end_min, c->n_sched_days, c->sched_days };
            if (ocw_encode_set_schedule(&w, OCW_PROTOCOL_VERSION, &sc) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_THREADS) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_list_threads lt = { c->op };
            if (ocw_encode_list_threads(&w, OCW_PROTOCOL_VERSION, &lt) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_THREAD_FOLLOW) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_thread_follow tf = { c->message_id, c->channel_id, c->op };
            if (ocw_encode_set_thread_follow(&w, OCW_PROTOCOL_VERSION, &tf) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_CHANNEL_THREAD_FOLLOW) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_channel_thread_follow sf = { c->channel_id, c->op };
            if (ocw_encode_set_channel_thread_follow(&w, OCW_PROTOCOL_VERSION, &sf) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_MARK_THREAD_READ) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_mark_thread_read mr = { c->message_id, c->server_time };
            if (ocw_encode_mark_thread_read(&w, OCW_PROTOCOL_VERSION, &mr) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_KEYWORDS) {
            uint8_t buf[OCW_MAX_KEYWORDS * (OCW_KEYWORD_MAX + 4) + 16];
            ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_slice terms[OCW_MAX_KEYWORDS];
            for (uint8_t i = 0; i < c->n_kw_terms; i++) terms[i] = ocw_slice_str(c->kw_terms[i]);
            ocw_set_keywords sk = { c->n_kw_terms, terms };
            if (ocw_encode_set_keywords(&w, OCW_PROTOCOL_VERSION, &sk) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_PRIORITY) {
            uint8_t buf[OCW_MAX_PRIORITY * 8 + 16];
            ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_priority sp = { c->n_pri_people, c->pri_people };
            if (ocw_encode_set_priority(&w, OCW_PROTOCOL_VERSION, &sp) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_SEARCH_EXCLUDE) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_search_exclude se = { c->channel_id, c->op };
            if (ocw_encode_set_search_exclude(&w, OCW_PROTOCOL_VERSION, &se) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_USER_MUTE) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_user_mute sm = { c->mute_user_id, (uint8_t)(c->op ? 1 : 0) };
            if (ocw_encode_set_user_mute(&w, OCW_PROTOCOL_VERSION, &sm) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_BLOCK) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_block sb = { c->block_user_id, (uint8_t)(c->op ? 1 : 0) };
            if (ocw_encode_set_block(&w, OCW_PROTOCOL_VERSION, &sb) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_DM_PRIVACY) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_set_dm_privacy(&w, OCW_PROTOCOL_VERSION, c->op) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_BLOCKS) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_list_blocks(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_READ_RECEIPTS) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_read_receipts rr = { (uint8_t)(c->message_id ? 1 : 0) };
            if (ocw_encode_read_receipts(&w, OCW_PROTOCOL_VERSION, &rr) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_SNOOZE) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_snooze ss = { (uint32_t)c->message_id };
            if (ocw_encode_set_snooze(&w, OCW_PROTOCOL_VERSION, &ss) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_NOTIFY_PREFS) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_list_notify_prefs(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_SETTING) {
            static uint8_t buf[OCW_MAX_FRAME_SIZE]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_client_setting cs = { ocw_slice_str(n->client_type),
                                         ocw_slice_str(c->body ? c->body : ""),
                                         ocw_slice_str(c->body2 ? c->body2 : "") };
            if (ocw_encode_set_client_setting(&w, OCW_PROTOCOL_VERSION, &cs) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_DRAFT) {
            static uint8_t buf[OCW_MAX_FRAME_SIZE]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            /* body2 carries the recipient list for an UNADDRESSED draft
             * (REQ-229); empty for the ordinary channel case. */
            ocw_set_draft sd = { c->channel_id, c->message_id,
                                ocw_slice_str(c->body2 ? c->body2 : ""),
                                ocw_slice_str(c->body ? c->body : ""),
                                c->draft_id, ocw_slice_str(c->body3 ? c->body3 : "") };   /* named (REQ-223) */
            if (ocw_encode_set_draft(&w, OCW_PROTOCOL_VERSION, &sd) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SCHEDULE) {
            static uint8_t buf[OCW_MAX_FRAME_SIZE]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_schedule_message sm = { c->channel_id, c->message_id, c->server_time,
                                       ocw_slice_str(c->body ? c->body : "") };
            if (ocw_encode_schedule_message(&w, OCW_PROTOCOL_VERSION, &sm) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_SCHEDULED) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_list_scheduled(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_CANCEL_SCHEDULED) {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_cancel_scheduled cs = { c->message_id };
            if (ocw_encode_cancel_scheduled(&w, OCW_PROTOCOL_VERSION, &cs) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_UPDATE_SCHEDULED) {
            static uint8_t buf[OCW_MAX_FRAME_SIZE]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_update_scheduled us = { c->message_id, c->server_time,
                                       ocw_slice_str(c->body ? c->body : "") };
            if (ocw_encode_update_scheduled(&w, OCW_PROTOCOL_VERSION, &us) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_DRAFTS) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_list_drafts(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_SETTINGS) {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_list_client_settings ls = { ocw_slice_str(n->client_type) };
            if (ocw_encode_list_client_settings(&w, OCW_PROTOCOL_VERSION, &ls) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_MARK_READ) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_client_ack ca = { c->channel_id, c->message_id };
            if (ocw_encode_client_ack(&w, OCW_PROTOCOL_VERSION, &ca) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_GET_CHANNEL_DESCRIPTION) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_get_channel_description gd = { c->channel_id };
            if (ocw_encode_get_channel_description(&w, OCW_PROTOCOL_VERSION, &gd) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_GET_CHANNEL_INFO) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_get_channel_info gi = { c->channel_id };
            if (ocw_encode_get_channel_info(&w, OCW_PROTOCOL_VERSION, &gi) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SUMMARIZE) {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_summarize sm = { c->req_id, c->channel_id, c->scope, c->start_ms, c->end_ms,
                                 c->scope == OCW_SUM_THREAD ? c->message_id : 0, c->scope == OCW_SUM_FILE ? c->message_id : 0 };
            if (ocw_encode_summarize(&w, OCW_PROTOCOL_VERSION, &sm) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SUMMARY_DETACH || c->type == OCA_CMD_SUMMARY_CANCEL) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_summary_req sr = { c->req_id };
            if (ocw_encode_summary_req(&w, OCW_PROTOCOL_VERSION, c->type == OCA_CMD_SUMMARY_DETACH
                    ? OCW_MSG_SUMMARY_DETACH : OCW_MSG_SUMMARY_CANCEL, &sr) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SUMMARY_OPEN) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_summary_open so = { c->req_id, c->message_id };
            if (ocw_encode_summary_open(&w, OCW_PROTOCOL_VERSION, &so) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SUMMARY_DISMISS) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_summary_dismiss sd = { c->message_id };
            if (ocw_encode_summary_dismiss(&w, OCW_PROTOCOL_VERSION, &sd) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_MARK_ALL_READ) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_mark_all_read(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_EMAIL) {
            uint8_t buf[320]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_email se = { ocw_slice_str(c->body ? c->body : "") };
            if (ocw_encode_set_email(&w, OCW_PROTOCOL_VERSION, &se) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_DISPLAY_NAME) {
            uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_display_name sn = { ocw_slice_str(c->body ? c->body : "") };
            if (ocw_encode_set_display_name(&w, OCW_PROTOCOL_VERSION, &sn) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_CHANNEL_INVITE || c->type == OCA_CMD_CHANNEL_KICK) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_channel_member_op mo = { c->channel_id, c->message_id };
            ocw_result rr = (c->type == OCA_CMD_CHANNEL_INVITE)
                ? ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &mo)
                : ocw_encode_remove_from_channel(&w, OCW_PROTOCOL_VERSION, &mo);
            if (rr == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_ROLE) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_role sr = { c->channel_id, c->op };   /* channel_id reused as user id, op = role */
            if (ocw_encode_set_role(&w, OCW_PROTOCOL_VERSION, &sr) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_INVITE_USER) {
            uint8_t buf[320]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            /* op = role; body = the address, or none for a bearer token */
            ocw_invite_user iu = { c->op, c->body ? ocw_slice_str(c->body) : (ocw_slice){ NULL, 0 }, c->uses };
            if (ocw_encode_invite_user(&w, OCW_PROTOCOL_VERSION, &iu) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_GET_PROFILE || c->type == OCA_CMD_SET_VOICE) {
            if (c->type == OCA_CMD_SET_VOICE) {
                snprintf(n->pp.voice, sizeof n->pp.voice, "%s", c->body ? c->body : "");
                n->pp.on = 1;
            }
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_get_profile gp = { c->type == OCA_CMD_SET_VOICE ? 0 : c->channel_id };
            if (ocw_encode_get_profile(&w, OCW_PROTOCOL_VERSION, &gp) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_PROFILE_FIELD) {
            uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_profile_field sf = { c->message_id, c->op, c->scope, c->uses,
                                        ocw_slice_str(c->body ? c->body : ""),
                                        ocw_slice_str(c->body2 ? c->body2 : "") };
            if (ocw_encode_set_profile_field(&w, OCW_PROTOCOL_VERSION, &sf) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_PROFILE_FIELD_VALUE) {
            uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_profile_field_value fv = { c->message_id, ocw_slice_str(c->body ? c->body : "") };
            if (ocw_encode_set_profile_field_value(&w, OCW_PROTOCOL_VERSION, &fv) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_OUT_OF_OFFICE) {
            uint8_t buf[OCW_OOO_MESSAGE_MAX + 64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_out_of_office so = { c->start_ms, c->end_ms, ocw_slice_str(c->body ? c->body : "") };
            if (ocw_encode_set_out_of_office(&w, OCW_PROTOCOL_VERSION, &so) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_ENABLE_USER) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_enable_user eu = { c->channel_id };
            if (ocw_encode_enable_user(&w, OCW_PROTOCOL_VERSION, &eu) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_RESET_CREDENTIAL) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_reset_credential rc = { c->channel_id, (uint8_t)(c->op ? 1 : 0) };
            if (ocw_encode_reset_credential(&w, OCW_PROTOCOL_VERSION, &rc) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_DEACTIVATE_SELF) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_deactivate_self(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_REMOVE_USER) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_remove_user ru = { c->channel_id };   /* channel_id reused as user id */
            if (ocw_encode_remove_user(&w, OCW_PROTOCOL_VERSION, &ru) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_CREATE_WEBHOOK && c->body) {
            uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_create_webhook cw = { c->channel_id, ocw_slice_str(c->body) };
            if (ocw_encode_create_webhook(&w, OCW_PROTOCOL_VERSION, &cw) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_CREATE_AGENT && c->body) {
            uint8_t buf[1024]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_create_agent m = { ocw_slice_str(c->body), ocw_slice_str(c->body2 ? c->body2 : ""),
                                  ocw_slice_str(c->body3 ? c->body3 : "") };
            if (ocw_encode_create_agent(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SYNC) {
            net_xfers(n, &k->xfer);                      /* those asked for before it are counted by its answer */
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_sync m = { c->message_id };
            if (ocw_encode_sync(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_RELEASE_NOTES && c->body) {
            uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_release_notes_get m = { ocw_slice_str(c->body) };
            if (ocw_encode_release_notes_get(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_MINT_AGENT_TOKEN && c->body) {
            uint8_t buf[1024]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_mint_agent_token m = { c->message_id, ocw_slice_str(c->body), ocw_slice_str(c->body3 ? c->body3 : "") };
            if (ocw_encode_mint_agent_token(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_REMOVE_AGENT || c->type == OCA_CMD_LIST_AGENT_TOKENS ||
            c->type == OCA_CMD_REVOKE_AGENT_TOKEN) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_result er;
            if (c->type == OCA_CMD_REMOVE_AGENT) {
                ocw_remove_agent m = { c->message_id };
                er = ocw_encode_remove_agent(&w, OCW_PROTOCOL_VERSION, &m);
            } else if (c->type == OCA_CMD_LIST_AGENT_TOKENS) {
                ocw_list_agent_tokens m = { c->message_id };
                er = ocw_encode_list_agent_tokens(&w, OCW_PROTOCOL_VERSION, &m);
            } else {
                ocw_revoke_agent_token m = { c->message_id, c->channel_id };
                er = ocw_encode_revoke_agent_token(&w, OCW_PROTOCOL_VERSION, &m);
            }
            if (er == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_CONNECTION_CODE || c->type == OCA_CMD_CONNECTION_DECIDE ||
            c->type == OCA_CMD_LIST_CONNECTIONS || c->type == OCA_CMD_REVOKE_CONNECTION) {
            uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_result er;
            if (c->type == OCA_CMD_CONNECTION_CODE) {
                ocw_connection_code m = { ocw_slice_str(c->body ? c->body : "") };
                er = ocw_encode_connection_code(&w, OCW_PROTOCOL_VERSION, &m);
            } else if (c->type == OCA_CMD_CONNECTION_DECIDE) {
                ocw_connection_decide m = { ocw_slice_str(c->body ? c->body : ""), (uint8_t)(c->op ? 1 : 0), (uint32_t)c->message_id };
                er = ocw_encode_connection_decide(&w, OCW_PROTOCOL_VERSION, &m);
            } else if (c->type == OCA_CMD_LIST_CONNECTIONS) {
                ocw_list_connections m = { (uint8_t)(c->op ? 1 : 0) };
                er = ocw_encode_list_connections(&w, OCW_PROTOCOL_VERSION, &m);
            } else {
                ocw_revoke_connection m = { c->message_id, (uint8_t)(c->op ? 1 : 0) };
                er = ocw_encode_revoke_connection(&w, OCW_PROTOCOL_VERSION, &m);
            }
            if (er == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_CREATE_OUTWH && c->body && c->body2) {
            uint8_t buf[4096]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_create_outgoing_webhook m;
            memset(&m, 0, sizeof m);
            m.url = ocw_slice_str(c->body);
            m.events = ocw_slice_str(c->body2);
            for (const char *q = c->body3 ? c->body3 : ""; *q && m.n_channels < OCW_OUTWH_MAX_CHANNELS; ) {
                char *end = NULL;
                unsigned long long v = strtoull(q, &end, 10);
                if (end == q) break;
                if (v) m.channels[m.n_channels++] = (uint64_t)v;
                q = end;
                while (*q == ' ') q++;
            }
            if (ocw_encode_create_outgoing_webhook(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_OUTWH || c->type == OCA_CMD_SET_OUTWH || c->type == OCA_CMD_DELETE_OUTWH) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_result er;
            if (c->type == OCA_CMD_LIST_OUTWH) {
                er = ocw_encode_list_outgoing_webhooks(&w, OCW_PROTOCOL_VERSION);
            } else if (c->type == OCA_CMD_SET_OUTWH) {
                ocw_set_outgoing_webhook m = { c->message_id, (uint8_t)(c->channel_id ? 1 : 0) };
                er = ocw_encode_set_outgoing_webhook(&w, OCW_PROTOCOL_VERSION, &m);
            } else {
                ocw_delete_outgoing_webhook m = { c->message_id };
                er = ocw_encode_delete_outgoing_webhook(&w, OCW_PROTOCOL_VERSION, &m);
            }
            if (er == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_UPLOAD_APP && c->blob && c->blob_len) {
            /* In pieces, in order: the daemon puts them together. */
            static uint8_t buf[OCW_APP_PIECE + 64];
            for (size_t off = 0; off < c->blob_len; off += OCW_APP_PIECE) {
                size_t len = c->blob_len - off < OCW_APP_PIECE ? c->blob_len - off : OCW_APP_PIECE;
                ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
                ocw_app_upload u = { (uint32_t)c->blob_len, (uint32_t)off, { c->blob + off, len } };
                if (ocw_encode_app_upload(&w, OCW_PROTOCOL_VERSION, &u) != OCW_OK ||
                    write_all(&k->link, buf, w.len, &n->stop) != 0) break;
            }
        }
        if (c->type == OCA_CMD_LIST_APPS || c->type == OCA_CMD_DECIDE_APP || c->type == OCA_CMD_UNINSTALL_APP ||
            c->type == OCA_CMD_APP_RUNTIME || c->type == OCA_CMD_APP_DELEGATE || c->type == OCA_CMD_APP_CODE) {
            uint8_t buf[4096]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);   /* a PEM key fits */
            ocw_result er = OCW_E_MALFORMED;
            if (c->type == OCA_CMD_LIST_APPS) er = ocw_encode_list_apps(&w, OCW_PROTOCOL_VERSION);
            else if (c->type == OCA_CMD_DECIDE_APP) {
                ocw_decide_app m = { c->message_id, (uint8_t)(c->channel_id ? 1 : 0) };
                er = ocw_encode_decide_app(&w, OCW_PROTOCOL_VERSION, &m);
            } else if (c->type == OCA_CMD_UNINSTALL_APP) {
                ocw_uninstall_app m = { c->message_id };
                er = ocw_encode_uninstall_app(&w, OCW_PROTOCOL_VERSION, &m);
            } else if (c->type == OCA_CMD_APP_RUNTIME) {
                ocw_set_app_runtime m = { c->message_id, (uint8_t)(c->channel_id ? 1 : 0) };
                er = ocw_encode_set_app_runtime(&w, OCW_PROTOCOL_VERSION, &m);
            } else if (c->type == OCA_CMD_APP_CODE) {
                ocw_app_code m = { (uint8_t)c->channel_id, ocw_slice_str(c->body ? c->body : "") };
                er = ocw_encode_app_code(&w, OCW_PROTOCOL_VERSION, &m);
            } else {
                ocw_app_delegate m = { (uint8_t)c->channel_id, ocw_slice_str(c->body ? c->body : "") };
                er = ocw_encode_app_delegate(&w, OCW_PROTOCOL_VERSION, &m);
            }
            if (er == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_APP_SECRET || c->type == OCA_CMD_ROTATE_APP_HOOK || c->type == OCA_CMD_APP_LINKS ||
            c->type == OCA_CMD_APP_LINK_REVOKE || c->type == OCA_CMD_ROTATE_APP_CLIENT_SECRET) {
            uint8_t buf[OCW_APP_SECRET_VALUE_MAX + 256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_result er;
            if (c->type == OCA_CMD_SET_APP_SECRET) {
                ocw_set_app_secret m = { c->message_id, ocw_slice_str(c->body ? c->body : ""), ocw_slice_str(c->body2 ? c->body2 : "") };
                er = ocw_encode_set_app_secret(&w, OCW_PROTOCOL_VERSION, &m);
            } else if (c->type == OCA_CMD_ROTATE_APP_HOOK) {
                ocw_rotate_app_hook m = { c->message_id };
                er = ocw_encode_rotate_app_hook(&w, OCW_PROTOCOL_VERSION, &m);
            } else if (c->type == OCA_CMD_ROTATE_APP_CLIENT_SECRET) {
                ocw_rotate_app_client_secret m = { c->message_id };
                er = ocw_encode_rotate_app_client_secret(&w, OCW_PROTOCOL_VERSION, &m);
            } else if (c->type == OCA_CMD_APP_LINKS) {
                ocw_app_links_get m = { (uint8_t)(c->channel_id ? 1 : 0) };
                er = ocw_encode_app_links_get(&w, OCW_PROTOCOL_VERSION, &m);
            } else {
                ocw_app_link_revoke m = { c->message_id, c->channel_id, ocw_slice_str(c->body ? c->body : "") };
                er = ocw_encode_app_link_revoke(&w, OCW_PROTOCOL_VERSION, &m);
            }
            if (er == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
            for (volatile uint8_t *z = buf; z < buf + w.len; z++) *z = 0;   /* a secret's value */
            if (c->type == OCA_CMD_SET_APP_SECRET && c->body2)
                for (volatile char *z = c->body2; *z; z++) *z = 0;
        }
        if (c->type == OCA_CMD_APP_GRANTS || c->type == OCA_CMD_APP_GRANT_REVOKE) {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_app_grant_revoke m = { c->message_id };
            ocw_result er = c->type == OCA_CMD_APP_GRANTS ? ocw_encode_app_grants_get(&w, OCW_PROTOCOL_VERSION)
                                                          : ocw_encode_app_grant_revoke(&w, OCW_PROTOCOL_VERSION, &m);
            if (er == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_APP_OPTIONS) {
            uint8_t buf[2200];
            ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_app_options_get m = { c->req_id, c->app_kind, c->channel_id, c->message_id, c->app_install, c->app_block, c->app_el,
                                      ocw_slice_str(c->body ? c->body : "") };
            if (ocw_encode_app_options_get(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_APP_ACTION || c->type == OCA_CMD_APP_VIEW_SUBMIT || c->type == OCA_CMD_APP_HOME) {
            static uint8_t buf[OCW_BLOCKS_MAX + 128];
            ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_result er;
            if (c->type == OCA_CMD_APP_ACTION) {
                ocw_app_action m = { c->app_kind, c->channel_id, c->message_id, c->app_install, c->app_block, c->app_el,
                                     ocw_slice_str(c->body ? c->body : "") };
                er = ocw_encode_app_action(&w, OCW_PROTOCOL_VERSION, &m);
            } else if (c->type == OCA_CMD_APP_VIEW_SUBMIT) {
                ocw_app_view_submit m = { c->app_install, c->app_kind, ocw_slice_str(c->body ? c->body : "") };
                er = ocw_encode_app_view_submit(&w, OCW_PROTOCOL_VERSION, &m);
            } else {
                ocw_app_home_get m = { c->app_install };
                er = ocw_encode_app_home_get(&w, OCW_PROTOCOL_VERSION, &m);
            }
            if (er == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_APP_COMMANDS || c->type == OCA_CMD_APP_RUN) {
            static uint8_t buf[OCW_MAX_BODY_SIZE + 128];
            ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_result er;
            if (c->type == OCA_CMD_APP_COMMANDS) {
                ocw_app_commands_get m = { c->channel_id };
                er = ocw_encode_app_commands_get(&w, OCW_PROTOCOL_VERSION, &m);
            } else {
                ocw_app_run m = { c->channel_id, c->app_thread, c->message_id, c->app_install, c->app_kind,
                                  ocw_slice_str(c->body ? c->body : "") };
                er = ocw_encode_app_run(&w, OCW_PROTOCOL_VERSION, &m);
            }
            if (er == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_WEBHOOKS) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_list_webhooks lw = { c->channel_id };
            if (ocw_encode_list_webhooks(&w, OCW_PROTOCOL_VERSION, &lw) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_DELETE_WEBHOOK) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_delete_webhook dw = { c->message_id };   /* message_id reused as webhook id */
            if (ocw_encode_delete_webhook(&w, OCW_PROTOCOL_VERSION, &dw) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_INVITES) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_list_invites(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_REVOKE_INVITE) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_revoke_invite ri = { c->message_id };
            if (ocw_encode_revoke_invite(&w, OCW_PROTOCOL_VERSION, &ri) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_WEBHOOK_STATE) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_webhook_state sw = { c->message_id, c->op };
            if (ocw_encode_set_webhook_state(&w, OCW_PROTOCOL_VERSION, &sw) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_ROTATE_WEBHOOK) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_rotate_webhook rw = { c->message_id };
            if (ocw_encode_rotate_webhook(&w, OCW_PROTOCOL_VERSION, &rw) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_REVOKE_SESSION) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_revoke_session rs = { c->message_id };
            if (ocw_encode_revoke_session(&w, OCW_PROTOCOL_VERSION, &rs) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_SESSIONS) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_list_sessions(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_FILE_CHANNELS) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_list_file_channels(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_STATUS) {
            uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_status ss = { ocw_slice_str(c->body ? c->body : ""),
                                 ocw_slice_str(c->body2 ? c->body2 : ""),
                                 c->message_id };
            if (ocw_encode_set_status(&w, OCW_PROTOCOL_VERSION, &ss) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_PROFILE) {
            uint8_t buf[1024]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            /* Unpack the \x1f-separated fields client.c packed, beside the
             * encode that consumes them. A field the sender left empty stays
             * empty here and clears the column: that is the user deleting it,
             * which is a thing they did. A sender that names fewer fields
             * than the frame has -- one that does not set a voice
             * (REQ-292) -- leaves the rest empty. */
            char pb[640]; const char *pf[7] = { "", "", "", "", "", "", "" };
            snprintf(pb, sizeof pb, "%s", c->body ? c->body : "");
            int np = 0; pf[np++] = pb;
            for (char *q = pb; *q && np < 7; q++)
                if (*q == '\x1f') { *q = '\0'; pf[np++] = q + 1; }
            ocw_set_profile sp = { ocw_slice_str(pf[0]), ocw_slice_str(pf[1]),
                                  ocw_slice_str(pf[2]), ocw_slice_str(pf[3]),
                                  ocw_slice_str(pf[4]), ocw_slice_str(pf[5]), ocw_slice_str(pf[6]) };
            if (ocw_encode_set_profile(&w, OCW_PROTOCOL_VERSION, &sp) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_CLOSED) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_closed sc = { c->channel_id, c->op };
            if (ocw_encode_set_closed(&w, OCW_PROTOCOL_VERSION, &sc) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_MUTE) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_mute sm = { c->channel_id, c->op, (uint32_t)c->message_id };   /* minutes (REQ-137) */
            if (ocw_encode_set_mute(&w, OCW_PROTOCOL_VERSION, &sm) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LIST_EMOJI) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_list_emoji(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_ADD_EMOJI && c->body) {
            uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_add_emoji ae = { ocw_slice_str(c->body), c->message_id };
            if (ocw_encode_add_emoji(&w, OCW_PROTOCOL_VERSION, &ae) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_DELETE_EMOJI && c->body) {
            uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_delete_emoji de = { ocw_slice_str(c->body) };
            if (ocw_encode_delete_emoji(&w, OCW_PROTOCOL_VERSION, &de) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_RENAME_EMOJI && c->body && c->body2) {
            uint8_t buf[192]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_rename_emoji re = { ocw_slice_str(c->body), ocw_slice_str(c->body2) };
            if (ocw_encode_rename_emoji(&w, OCW_PROTOCOL_VERSION, &re) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        /* User groups (REQ-307-309). */
        if (c->type == OCA_CMD_LIST_GROUPS) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_list_groups(&w, OCW_PROTOCOL_VERSION) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if ((c->type == OCA_CMD_CREATE_GROUP || c->type == OCA_CMD_UPDATE_GROUP) && c->body) {
            uint8_t buf[OCW_GROUP_HANDLE_MAX + OCW_GROUP_NAME_MAX + OCW_GROUP_DESC_MAX + 64];
            ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_update_group ug = { c->message_id, ocw_slice_str(c->body), ocw_slice_str(c->body2 ? c->body2 : ""),
                                   ocw_slice_str(c->body3 ? c->body3 : "") };
            ocw_result er;
            if (c->type == OCA_CMD_CREATE_GROUP) {
                ocw_create_group cg = { ug.handle, ug.name, ug.description };
                er = ocw_encode_create_group(&w, OCW_PROTOCOL_VERSION, &cg);
            } else {
                er = ocw_encode_update_group(&w, OCW_PROTOCOL_VERSION, &ug);
            }
            if (er == OCW_OK) (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_DELETE_GROUP) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_group_ref gr = { c->message_id };
            if (ocw_encode_delete_group(&w, OCW_PROTOCOL_VERSION, &gr) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_GROUP_ADD_MEMBERS || c->type == OCA_CMD_GROUP_REMOVE_MEMBERS) {
            ocw_group_members_op *gm = calloc(1, sizeof *gm);   /* 2 KB of ids: not the stack's */
            uint8_t buf[32 + 8 * OCW_MAX_CALL_INVITES]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            if (gm) {
                gm->group_id = c->message_id;
                gm->count = c->n_uids;
                for (uint16_t i = 0; i < c->n_uids; i++) gm->user_ids[i] = c->uids[i];
                if (ocw_encode_group_members_op(&w, OCW_PROTOCOL_VERSION,
                                               c->type == OCA_CMD_GROUP_ADD_MEMBERS ? OCW_MSG_GROUP_ADD_MEMBERS
                                                                                   : OCW_MSG_GROUP_REMOVE_MEMBERS,
                                               gm) == OCW_OK)
                    (void)write_all(&k->link, buf, w.len, &n->stop);
                free(gm);
            }
        }
        if (c->type == OCA_CMD_CHANNEL_ADD_GROUP || c->type == OCA_CMD_CHANNEL_REMOVE_GROUP) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_channel_group_op op = { c->channel_id, c->message_id };
            if (ocw_encode_channel_group_op(&w, OCW_PROTOCOL_VERSION,
                                           c->type == OCA_CMD_CHANNEL_ADD_GROUP ? OCW_MSG_CHANNEL_ADD_GROUP
                                                                               : OCW_MSG_CHANNEL_REMOVE_GROUP,
                                           &op) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_OPEN_GROUP_DM) {
            uint8_t buf[96]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_open_group_dm gd; memset(&gd, 0, sizeof gd);
            gd.count = (uint16_t)(c->n_gids > (int)OCW_MAX_GROUP_DM ? (int)OCW_MAX_GROUP_DM : c->n_gids);
            for (uint16_t i = 0; i < gd.count; i++) gd.user_ids[i] = c->gids[i];
            if (ocw_encode_open_group_dm(&w, OCW_PROTOCOL_VERSION, &gd) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_ADD_TO_DM) {
            uint8_t buf[112]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_add_to_dm ad; memset(&ad, 0, sizeof ad);
            ad.channel_id = c->channel_id;
            ad.history = c->op;
            ad.count = (uint16_t)c->n_gids;
            for (uint16_t i = 0; i < ad.count; i++) ad.user_ids[i] = c->gids[i];
            if (ocw_encode_add_to_dm(&w, OCW_PROTOCOL_VERSION, &ad) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_AVATAR) {
            uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_avatar sa = { c->message_id };
            if (ocw_encode_set_avatar(&w, OCW_PROTOCOL_VERSION, &sa) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_SET_NOTIFY_DEFAULT) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_notify_default sd = { c->op };
            if (ocw_encode_set_notify_default(&w, OCW_PROTOCOL_VERSION, &sd) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_STT_SEGMENT) {
            /* A failed write is a dropped connection, which the read side
             * notices; the segment is lost with it, as its audio is kept
             * nowhere to resend from. */
            (void)send_stt_segment(&k->link, &n->stop, &n->stt, c);
        }
        if (c->type == OCA_CMD_SET_READ_CURSOR) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_read_cursor sc = { c->channel_id, c->message_id };
            if (ocw_encode_set_read_cursor(&w, OCW_PROTOCOL_VERSION, &sc) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LISTEN_FETCH || (c->type == OCA_CMD_VOICE_PREVIEW && c->body) ||
            (c->type == OCA_CMD_UPLOAD && c->body) || c->type == OCA_CMD_FETCH ||
            c->type == OCA_CMD_FETCH_PREVIEW || c->type == OCA_CMD_FETCH_PAGE ||
            (c->type == OCA_CMD_POST_FILES && c->n_paths) ||
            (c->type == OCA_CMD_DOWNLOAD && c->body) || (c->type == OCA_CMD_EXPORT && c->body) ||
            (c->type == OCA_CMD_POST_VIDEO && c->blob && c->blob2) ||
            (c->type == OCA_CMD_POST_SNIPPET && c->blob && c->blob_len) ||
            (c->type == OCA_CMD_POST_AUDIO_CLIP && c->blob && c->blob_len)) {
            xq_add(&n->xq, c);             /* owned by the queue now */
            continue;
        }
        if (c->type == OCA_CMD_DROP_PAGES) {
            /* Those waiting are forgotten; the one being drawn is told to stop, and
             * the next starts on its answer, so none is taken for another's. */
            xqueue *q = &n->xq;
            for (size_t i = 0; i < q->n;) {
                if (q->q[i]->type == OCA_CMD_FETCH_PAGE && q->q[i]->message_id == c->message_id) {
                    oca_cmd_free(q->q[i]);
                    memmove(q->q + i, q->q + i + 1, (q->n - i - 1) * sizeof *q->q);
                    q->n--;
                } else i++;
            }
            if (q->active && !q->dropped && q->active->type == OCA_CMD_FETCH_PAGE && q->active->message_id == c->message_id && k->xfer.mode == 7) {
                uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
                ocw_transfer_cancel tc = { c->message_id };
                if (ocw_encode_transfer_cancel(&w, OCW_PROTOCOL_VERSION, &tc) == OCW_OK)
                    (void)write_all(&k->link, buf, w.len, &n->stop);
                q->dropped = 1;
            }
        }
        if (c->type == OCA_CMD_CANCEL_TRANSFER) {
            xqueue *q = &n->xq;
            for (size_t i = 0; i < q->n;) {
                if (q->q[i]->xfer_tag == c->xfer_tag) {
                    oca_cmd_free(q->q[i]);
                    memmove(q->q + i, q->q + i + 1, (q->n - i - 1) * sizeof *q->q);
                    q->n--;
                } else i++;
            }
            if (q->active && q->active->xfer_tag == c->xfer_tag && (k->xfer.mode != 0 || q->unsent)) {
                q->unsent = 0;                     /* waiting for the next connection: no more */
                if ((k->xfer.mode == 1 || k->xfer.mode == 2) && k->xfer.id) {
                    uint8_t buf[24]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
                    ocw_transfer_cancel tc = { k->xfer.id };
                    if (ocw_encode_transfer_cancel(&w, OCW_PROTOCOL_VERSION, &tc) == OCW_OK)
                        (void)write_all(&k->link, buf, w.len, &n->stop);
                }
                xfer_notice(&k->ctx, 2, "cancelled");
                xfer_reset(&k->xfer);
            }
        }
        if (c->type == OCA_CMD_OPEN_DM) {
            uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_open_dm od = { c->channel_id };   /* channel_id reused as target user id */
            if (ocw_encode_open_dm(&w, OCW_PROTOCOL_VERSION, &od) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
        }
        if (c->type == OCA_CMD_LOGOUT) {
            uint8_t buf[96]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            /* op = scope. This session is named by its token (PROTOCOL.md §4.4):
             * a LOGOUT without one revokes nothing, and the session would
             * outlive the sign-out. */
            ocw_logout lo = { c->op, { NULL, 0 } };
            if (c->op == OCW_LOGOUT_THIS && k->sess && k->have_sess && *k->have_sess)
                lo.session_token = (ocw_slice){ k->sess, OCW_SESSION_TOKEN_LEN };
            if (ocw_encode_logout(&w, OCW_PROTOCOL_VERSION, &lo) == OCW_OK)
                (void)write_all(&k->link, buf, w.len, &n->stop);
            /* The daemon revokes + closes; treat it as a graceful stop (and
             * do not session-reconnect — the session is now dead, so drop the
             * stored token too). */
            if (cs) cs->logged_out = 1;
            oca_cmd_free(c);
            return RC_STOP;
        }
        oca_cmd_free(c);
    }
    xq_pump(&k->ctx);

    if (k->link.mem) {
        /* Stepped: whatever earlier reads left whole in the buffer, then
         * everything fed so far, a read's worth at a time as from a socket;
         * a close the test made ends it after that. */
        net_mem *m = k->link.mem;
        do {
            if (dispatch(&k->fb, n->to_ui, &k->ctx) < 0) return RC_LOST;
            xq_pump(&k->ctx);
        } while (m->in_len && mem_read(m, &k->fb) == 0);
        return m->in_closed || n->xq.unsent ? RC_LOST : RC_SERVING;
    }

    /* Pending first: a TLS record holds up to 16 KiB and one read takes 4,
     * so after the first read the rest sits decrypted inside TLS, where the
     * socket poll cannot see it. Polling alone waited 50 ms per read on data
     * already here — invisible for a message, minutes for a video. */
    int ready = ocn_tls_pending(&k->tls) > 0;
    if (!ready) {
        int pr = k->wake.rd >= 0 ? ocn_poll_wake(k->fd, 0, &k->wake, 50) : (ocn_poll(k->fd, 0, 50) > 0);
        if (pr > 0 && (pr & 2)) ocn_wake_drain(&k->wake);   /* media queued: the top of the loop writes it */
        ready = pr > 0 && (pr & 1);
    }
    /* Nothing more can be written, and what the daemon had sent is read. */
    if (!ready && n->xq.unsent) return RC_LOST;
    if (ready) {
        uint8_t buf[4096]; size_t rn = 0;
        ocn_tls_status st = ocn_tls_read(&k->tls, buf, sizeof buf, &rn);
        if (st == OCN_TLS_OK) {
            if (ocw_framebuf_push(&k->fb, buf, rn) != 0 || dispatch(&k->fb, n->to_ui, &k->ctx) < 0) return RC_LOST;
            xq_pump(&k->ctx);
        } else if (st == OCN_TLS_CLOSED || st == OCN_TLS_ERROR) {
            return RC_LOST;
        }
    }
    return RC_SERVING;
}

/* The connection's end, however far it got. */
static void conn_close(oca_net *n, net_conn *k) {
    if (k->stage == CONN_SERVING) {
        /* A message still waiting for its action when the connection goes is
         * handed on as it stands; the next connection's backfill brings the rest. */
        held_release(&k->ctx, n->to_ui);
        oca_queue_destroy(&k->heldq);
    }
    if (k->stage != CONN_NONE) {
        /* The daemon holds a closed connection's seat in its call for a rejoin
         * (REQ-152); this side stops the audio at once -- its token is dead -- and
         * rejoins once a connection signs in again. */
        oca_callsig_set_wake(&n->calls, NULL, NULL);   /* no call engine thread touches it after this */
        ocn_wake_close(&k->wake);
        oca_callsig_lost(&n->calls, n->to_ui, oca_model_now_ms());
        xfer_reset(&k->xfer);   /* close any half-done transfer file */
        xq_requeue(&n->xq);
        while (k->ctx.obox && k->ctx.obox->n_making) made(k->ctx.obox, n->to_ui, 0, 0, 0);   /* nobody can say now */
        ocw_framebuf_free(&k->fb);
        if (k->tls_up) {
            ocn_tls_conn_free(&k->tls);
            ocn_tls_client_free(&k->cli);
        }
        if (k->fd >= 0) ocn_closesock(k->fd);
        /* What a stepped connection was fed and had not read was this one's. */
        if (k->link.mem) { k->link.mem->in_len = k->link.mem->in_off = 0; k->link.mem->in_closed = k->link.mem->out_gone = 0; }
    }
    k->stage = CONN_NONE;
}

/* One connection lifecycle on the network thread: dial → TLS → handshake → auth
 * → serve, then clean up. `reconnecting` selects session-token auth
 * (OCW_AUTH_SESSION) over what a sign-in brought back; the AUTH_OK session token
 * is captured into `sess`/`*have_sess` (kept across reconnects — the daemon
 * issues no new token on reconnect). Returns RC_STOP (graceful quit/logout),
 * RC_LOST (dropped — a session reconnect may follow), or RC_FATAL (version/auth
 * reject — do not retry), or the other RC_ a sign-in ends an attempt with.
 * `*served` is set once the serve loop is entered, so the caller can shorten
 * the backoff after a live session. */
static int run_connection(oca_net *n, int reconnecting,
                          uint8_t sess[OCW_SESSION_TOKEN_LEN], int *have_sess,
                          hwtab *hw, int *served, conn_store *cs) {
    net_conn k;
    memset(&k, 0, sizeof k);
    k.fd = -1;
    k.wake.rd = k.wake.wr = -1;   /* opened for serving; closed at drop */
    *served = 0;
    int rc = conn_open(n, &k, reconnecting, sess, have_sess, hw, cs);
    if (rc == RC_SERVING) {
        *served = 1;
        rc = RC_LOST;
        n->serving = 1;
        while (!n->stop) {
            int t = conn_turn(n, &k, cs, hw);
            net_xfers(n, &k.xfer);
            if (t != RC_SERVING) { rc = t; break; }
        }
        n->serving = 0;
    }
    conn_close(n, &k);
    return rc;
}

/* The loop's start: the store opened, and the pin and a still-valid session
 * token for this workspace loaded (ARCH-58), so the first connect can judge the
 * certificate and sign in silently with the token. */
static void run_begin(oca_net *n, net_run *r) {
    memset(r, 0, sizeof *r);
    r->outbox.owner = n;                  /* the count goes to this workspace, not a global */
    oca_hostport(n->host, n->port, r->legacy, sizeof r->legacy);
    /* Filed under the workspace the person named, not the address resolution
     * produced for it (oca_workspace_key). */
    snprintf(r->workspace, sizeof r->workspace, "%s", n->ws_key[0] ? n->ws_key : r->legacy);
    r->cs.workspace = r->workspace;
    r->cs.obox = &r->outbox;
    /* With Remember-me off nothing about the SESSION is kept — no token, no owner,
     * no device key, no book entry — but the pin still is: it is not a secret, and
     * without it every connection to this workspace would be a first connection,
     * trusting whatever certificate it met (ARCH-10). */
    r->opened = n->store_path ? oca_store_open(n->store_path) : NULL;
    r->cs.pins = r->opened;
    r->cs.store = n->pin_only ? NULL : r->opened;
    if (r->opened) {
        oca_store_set_secret(r->opened, n->secret);   /* token -> keyring if available */
        /* An entry from when the key was the address moves to the name, once. */
        if (r->cs.store) oca_store_adopt(r->opened, r->workspace, r->legacy);
        r->cs.have_pin = oca_store_load_pin(r->opened, r->workspace, r->cs.pin);
    }
    /* A sign-in the person has just made (the browser's token in hand) is the
     * one to present: whatever session the store holds for this workspace is
     * somebody's earlier one, and it is replaced by this sign-in's. */
    if (r->cs.store && !n->oidc_token) {
        uint64_t now_ms = ocs_clock_wall_ms();
        if (oca_store_load_session(r->cs.store, r->workspace, r->sess, NULL, now_ms)) {
            r->have_sess = 1;
            r->reconnecting = 1;   /* use OCW_AUTH_SESSION on the very first connect */
        }
    }
}

/* Before each connection: the person said to trust the certificate shown them,
 * so remember it, and this attempt presents it (cert_judge). */
static void run_before(oca_net *n, net_run *r) {
    if (atomic_exchange(&n->trust_pending, 0)) {
        memcpy(r->cs.pin, n->trust_fp, sizeof r->cs.pin);
        r->cs.have_pin = 1;
        if (r->cs.pins && !oca_store_save_pin(r->cs.pins, r->workspace, r->cs.pin) && !n->keyring_refused_told) {
            n->keyring_refused_told = 1;
            push_simple(n->to_ui, OCA_EV_KEYRING_REFUSED, 0);
        }
        r->reach_notified = 0;
    }
}

/* After a connection ended with `rc`: what the frontend is told, and what the
 * loop does next (NEXT_*). `*until` is when a wait for the clock is over. */
static int run_after(oca_net *n, net_run *r, int rc, int served, uint64_t *until) {
    /* A browser still waiting got no answer from the daemon: the connection
     * that was to present its token never got that far. */
    signin_answer(n, OCA_LOOPBACK_REFUSED, "OpenChime could not reach the workspace to finish signing in.");
    push_simple(n->to_ui, OCA_EV_DISCONNECTED, 0);   /* this connection ended */
    if (r->cs.store && r->cs.logged_out) oca_store_clear_session(r->cs.store, r->workspace);
    /* Distinguish "unreachable" from "login failed" (REQ-011): a drop before
     * ever serving, without a fatal auth reject, is a connectivity problem. */
    if (served) r->reach_notified = 0;
    else if (rc == RC_CERT_UNPUBLISHED && !r->reach_notified) {
        push_err_ex(n->to_ui, OCA_CERR_CERT, 0, OCA_UNPUBLISHED_SENTENCE);
        r->reach_notified = 1;
    }
    else if ((rc == RC_CERT_CHANGED || rc == RC_CERT_UNTRUSTED) && !r->reach_notified) {
        /* What the person is asked to judge: the fingerprint, and whether a
         * certificate they trusted before has been replaced. */
        oca_ev *e = oca_ev_new(OCA_EV_CERT_UNTRUSTED);
        if (e) {
            e->body = strdup(n->seen.fp_hex);
            if (n->seen.der_len && (e->der = malloc(n->seen.der_len))) {
                memcpy(e->der, n->seen.der, n->seen.der_len);
                e->der_len = n->seen.der_len;
            }
            e->status = rc == RC_CERT_CHANGED;
            oca_queue_push(n->to_ui, e);
        }
        push_err_ex(n->to_ui, OCA_CERR_CERT, 0, rc == RC_CERT_CHANGED
            ? "the server's certificate has changed since you trusted it: if you did not "
              "expect that, someone may be in the way; check its fingerprint before trusting it"
            : "the server's certificate is not from an authority this computer trusts: check "
              "its fingerprint with the workspace's administrator before trusting it");
        r->reach_notified = 1;
    }
    else if (rc == RC_LOST && !r->reach_notified) {
        push_err_ex(n->to_ui, OCA_CERR_UNREACHABLE, 0, "could not reach the server");
        r->reach_notified = 1;
    }
    if (rc == RC_STOP || n->stop) return NEXT_STOP;
    /* The person is in their browser. Five minutes, or until they cancel. */
    if (rc == RC_BROWSER) { *until = oca_model_now_ms() + 300u * 1000u; return NEXT_BROWSER; }
    /* The versions differ: no retry will change that, and the saved session is
     * not in doubt -- keep it for when the app or the workspace is updated, and
     * leave the reason the frontend was told standing. */
    if (rc == RC_VERSION) return NEXT_STOP;
    if (rc == RC_FATAL) {
        /* A session token (stored or reconnect) was rejected: drop it and
         * give up: signing in again is the person's to start. */
        if (r->reconnecting && r->cs.store) oca_store_clear_session(r->cs.store, r->workspace);
        /* A session that was good and is not any more — expired, revoked, the
         * account removed — with no credential to try instead. Said as what it
         * is, so a frontend can open the sign-in instead of showing an error. */
        if (r->reconnecting) push_simple(n->to_ui, OCA_EV_SIGNED_OUT, 0);
        return NEXT_STOP;
    }
    /* A certificate the person must judge: wait for them. Trusting it
     * (oca_net_trust_cert) connects again at once; so does a retry
     * (oca_net_reconnect), which asks again -- the way back for someone who
     * declined, or closed the question unanswered. Stopping ends it. */
    if (rc == RC_CERT_UNTRUSTED || rc == RC_CERT_CHANGED) return NEXT_CERT;
    /* A device code still waiting: its secret outlives the connection, so
     * connect again and poll on. */
    if (!r->have_sess && rc == RC_LOST && n->device && n->device_secret[0]) {
        *until = oca_model_now_ms() + 2000;
        return NEXT_DEVICE;
    }
    if (!r->have_sess) return NEXT_STOP;   /* never authenticated: nothing to reconnect with */
    /* Connection lost mid-session: back off, then reconnect with the token.
     * A connection that actually served resets the backoff so the first
     * retry is prompt; repeated connect/auth failures grow it. */
    r->backoff_ms = served ? 500 : (r->backoff_ms ? (r->backoff_ms < 4000 ? r->backoff_ms * 2 : 4000) : 500);
    {
        char msg[96];
        /* State only, no keybinding: the core is frontend-agnostic, so each
         * UI adds its own affordance (the TUI a Ctrl+R hint, the GUI its
         * "Retry now" button). A TUI chord leaking into the GUI banner is
         * what this used to do. */
        snprintf(msg, sizeof msg, "Connection lost: reconnecting in %ds…",
                 (r->backoff_ms + 999) / 1000);
        push_err_ex(n->to_ui, OCA_CERR_RECONNECTING, 0, msg);
    }
    /* Publish the deadline so a frontend can tick it down. The
     * error string can only say the delay once, which is why the GUI banner
     * showed a number that never moved. */
    {
        oca_ev *e = oca_ev_new(OCA_EV_BACKOFF);
        if (e) { e->server_time = oca_model_now_ms() + (uint64_t)r->backoff_ms; oca_queue_push(n->to_ui, e); }
    }
    n->reconnect_now = 0;
    /* The backoff on the one clock, so a test that holds it moves it. */
    *until = oca_model_now_ms() + (uint64_t)r->backoff_ms;
    return NEXT_BACKOFF;
}

/* The browser came back (`lr`, with what it brought in `query`), or did not:
 * NEXT_AGAIN to connect and present its token, or NEXT_STOP. */
static int run_browser_back(oca_net *n, oca_loopback_result lr, char *query) {
    char tok[8192];
    /* The tab that came back waits on this listener for its answer. */
    n->answer_lb = n->loopback;
    n->loopback = NULL;
    if (n->stop) return NEXT_STOP;
    n->oidc_state[0] = '\0';
    /* The relay sends a token; a direct connection's provider, a code and
     * the state the daemon began with -- presented the same way. */
    if (lr == OCA_LOOPBACK_OK && (oct_query_get(query, "token", tok, sizeof tok) == 1 ||
                                 (oct_query_get(query, "code", tok, sizeof tok) == 1 &&
                                  oct_query_get(query, "state", n->oidc_state, sizeof n->oidc_state) == 1))) {
        n->oidc_token = strdup(tok);
        oca_signin_wipe(tok, sizeof tok);
        oca_signin_wipe(query, 8192);
        if (n->oidc_token) return NEXT_AGAIN;   /* connect again and present it */
    }
    char why[200] = "";
    if (lr == OCA_LOOPBACK_OK) oct_query_get(query, "error", why, sizeof why);
    signin_forget(n);
    const char *said = lr == OCA_LOOPBACK_CANCELLED ? "sign-in cancelled"
                     : lr == OCA_LOOPBACK_TIMEOUT   ? "sign-in timed out: try again"
                     : why[0] ? why : "the browser sign-in did not finish";
    signin_answer(n, OCA_LOOPBACK_REFUSED, said);
    push_err_ex(n->to_ui, lr == OCA_LOOPBACK_CANCELLED ? OCA_CERR_SIGNIN_CANCELLED :
                          lr == OCA_LOOPBACK_TIMEOUT   ? OCA_CERR_SIGNIN_TIMEOUT : OCA_CERR_SIGNIN_UNFINISHED,
                0, said);
    return NEXT_STOP;
}

/* The person judged the certificate (trusted it), or asked to retry. */
static void run_cert_back(oca_net *n, net_run *r) {
    if (n->reconnect_now) r->reach_notified = 0;   /* a retry asks again */
    n->reconnect_now = 0;
}

/* The backoff is over: attempting now, with the session. */
static void run_backoff_over(oca_net *n, net_run *r) {
    n->reconnect_now = 0;
    oca_ev *e = oca_ev_new(OCA_EV_BACKOFF);      /* attempting now */
    if (e) { e->server_time = 0; oca_queue_push(n->to_ui, e); }
    r->reconnecting = 1;
}

static void run_end(oca_net *n, net_run *r) {
    signin_answer(n, OCA_LOOPBACK_UNKNOWN, NULL);   /* stopped with a tab still waiting */
    oca_store_close(r->opened);
    r->opened = NULL;
    obox_free(&r->outbox);
    hwtab_free(&r->hw);
}

/* The net thread: run one connection after another, silently reconnecting with
 * the session token after an unexpected drop (REQ-100). The model is preserved
 * across reconnects (dedup on high-water), so a blip is invisible beyond a brief
 * status line. Gives up on a graceful stop, a fatal reject, or before ever
 * authenticating (no session token to reconnect with). */
/* A client started by its workspace's name: where its server is, before the
 * first connection, told to the UI either way. 1 to go on and connect. */
static int net_find(oca_net *n) {
    if (!n->find[0]) return 1;
    oca_endpoint ep;
    memset(&ep, 0, sizeof ep);
    oca_resolve_status st = n->finder(n->find, &ep, &n->stop);
    int found = 0;
    if (!n->stop) {
        oca_ev *e = oca_ev_new(OCA_EV_FOUND);
        found = st == OCA_RESOLVE_OK;
        if (found) {
            snprintf(n->host, sizeof n->host, "%s", ep.host);
            n->port = ep.port;
            n->have_published_pin = ep.fingerprint[0] &&
                                    oca_wellknown_fingerprint_bytes(ep.fingerprint, n->published_pin) == 0;
        }
        if (e) {
            e->status = (uint8_t)st;
            e->body = strdup(n->host);
            e->count = (uint32_t)n->port;
            oca_queue_push(n->to_ui, e);
        }
    }
    return found;
}

static void net_run_all(oca_net *n) {
    if (!net_find(n)) return;
    net_run *r = calloc(1, sizeof *r);
    if (!r) return;
    run_begin(n, r);
    while (!n->stop) {
        net_works(n);
        run_before(n, r);
        int served = 0;
        int rc = run_connection(n, r->reconnecting, r->sess, &r->have_sess, &r->hw, &served, &r->cs);
        uint64_t until = 0;
        int next = run_after(n, r, rc, served, &until);
        if (next == NEXT_STOP) break;
        if (next == NEXT_BROWSER) {
            char query[8192];
            oca_loopback_result lr = OCA_LOOPBACK_ERROR;
            /* Five minutes on the clock, a second at a time so a stop is seen. */
            uint64_t deadline = oca_model_now_ms() + 300u * 1000u;
            net_rests(n, deadline);
            for (uint64_t now = oca_model_now_ms(); now < deadline && !n->stop; now = oca_model_now_ms()) {
                uint64_t left = deadline - now;
                lr = oca_loopback_wait(n->loopback, left < 1000 ? (int)left : 1000, &n->signin_cancel, query, sizeof query);
                if (lr != OCA_LOOPBACK_TIMEOUT) break;
            }
            net_works(n);
            if (run_browser_back(n, lr, query) == NEXT_STOP) break;
        } else if (next == NEXT_CERT) {
            net_rests(n, UINT64_MAX);
            while (!n->stop && !atomic_load(&n->trust_pending) && !n->reconnect_now)
                ocs_nanosleep(50 * 1000 * 1000);
            if (n->stop) break;
            run_cert_back(n, r);
        } else if (next == NEXT_DEVICE) {
            net_rests(n, until);
            while (!n->stop && oca_model_now_ms() < until)
                ocs_nanosleep(20 * 1000 * 1000);
        } else if (next == NEXT_BACKOFF) {
            net_rests(n, until);
            while (!n->stop && !n->reconnect_now && oca_model_now_ms() < until) {
                ocs_nanosleep(20 * 1000 * 1000);
                oca_callsig_tick(&n->calls, oca_model_now_ms(), NULL, NULL, n->to_ui);   /* a rejoin's deadline */
            }
            run_backoff_over(n, r);
        }
    }
    run_end(n, r);
    free(r);
}

static void *net_thread(void *arg) {
    oca_net *n = arg;
    net_run_all(n);
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    atomic_store(&n->ended, 1);
#endif
    return NULL;
}

/* ---- the stepped connection ---- */

/* The loop's next step once a connection has ended: 1 while it goes on, 0 when
 * it is over. */
static int step_after(oca_net *n, net_step *s, int rc, int served) {
    uint64_t until = 0;
    s->next = run_after(n, &s->run, rc, served, &until);
    s->until = until;
    if (s->next == NEXT_STOP) { s->done = 1; return 0; }
    return 1;
}

int oca_net_step(oca_net *n) {
    if (!n || !n->step || n->step->done) return 0;
    net_step *s = n->step;
    net_run *r = &s->run;
    if (s->next == NEXT_SERVING) {
        int t = n->stop ? RC_LOST : conn_turn(n, &s->conn, &r->cs, &r->hw);
        if (t == RC_SERVING) return 1;
        conn_close(n, &s->conn);
        return step_after(n, s, t, 1);
    }
    /* A wait: over, or this step is all waiting. */
    uint64_t now = oca_model_now_ms();
    if (s->next == NEXT_BROWSER) {
        oca_loopback_result lr;
        if (n->signin_cancel)       lr = OCA_LOOPBACK_CANCELLED;
        else if (s->browser_back)   lr = OCA_LOOPBACK_OK;
        else if (now >= s->until)   lr = OCA_LOOPBACK_TIMEOUT;
        else return 1;
        s->browser_back = 0;
        if (run_browser_back(n, lr, s->query) == NEXT_STOP) { s->done = 1; return 0; }
    } else if (s->next == NEXT_CERT) {
        if (!atomic_load(&n->trust_pending) && !n->reconnect_now) return 1;
        run_cert_back(n, r);
    } else if (s->next == NEXT_DEVICE) {
        if (now < s->until) return 1;
    } else if (s->next == NEXT_BACKOFF) {
        if (!n->reconnect_now && now < s->until) {
            oca_callsig_tick(&n->calls, now, NULL, NULL, n->to_ui);   /* a rejoin's deadline */
            return 1;
        }
        run_backoff_over(n, r);
    }
    /* Connect, or carry on with the connection waiting in its device flow. */
    if (s->next != NEXT_PENDING) {
        run_before(n, r);
        memset(&s->conn, 0, sizeof s->conn);
        s->conn.fd = -1;
        s->conn.wake.rd = s->conn.wake.wr = -1;
    }
    int rc = conn_open(n, &s->conn, r->reconnecting, r->sess, &r->have_sess, &r->hw, &r->cs);
    if (rc == RC_PENDING) { s->next = NEXT_PENDING; return 1; }
    if (rc == RC_SERVING) {
        /* Served at once, so what was fed after AUTH_OK is read in this step. */
        s->next = NEXT_SERVING;
        return oca_net_step(n);
    }
    conn_close(n, &s->conn);
    return step_after(n, s, rc, 0);
}

void oca_net_step_feed(oca_net *n, const uint8_t *bytes, size_t len) {
    if (!n || !n->step) return;
    net_mem *m = &n->step->mem;
    (void)bytes_append(&m->in, &m->in_len, &m->in_cap, bytes, len);
}

void oca_net_step_close(oca_net *n) {
    if (n && n->step) n->step->mem.in_closed = 1;
}

void oca_net_step_gone(oca_net *n) {
    if (n && n->step) n->step->mem.out_gone = 1;
}

size_t oca_net_step_take(oca_net *n, uint8_t **out) {
    *out = NULL;
    if (!n || !n->step || !n->step->mem.out_len) return 0;
    net_mem *m = &n->step->mem;
    size_t len = m->out_len;
    *out = m->out;
    m->out = NULL;
    m->out_len = m->out_cap = 0;
    return len;
}

#ifdef OC_TEST_SEAMS
void oca_net_seam_step_peer(oca_net *n, const unsigned char fp[32], int ca_trusted, const uint8_t *der, size_t der_len) {
    if (!n || !n->step) return;
    net_step *s = n->step;
    if (!fp) { s->have_peer = 0; return; }
    memset(&s->peer, 0, sizeof s->peer);
    s->peer.ca_trusted = ca_trusted;
    s->peer.have_fp = 1;
    memcpy(s->peer.fp, fp, sizeof s->peer.fp);
    if (der && der_len <= sizeof s->peer_der) {
        memcpy(s->peer_der, der, der_len);
        s->peer.der = s->peer_der;
        s->peer.der_len = der_len;
    }
    s->have_peer = 1;
}
#endif

const char *oca_net_step_sni(oca_net *n) { return n && n->step ? n->step->sni : ""; }

int oca_net_step_connections(oca_net *n) { return n && n->step ? n->step->connections : 0; }

int oca_net_step_browser(oca_net *n, const char *request, size_t len) {
    if (!n || !n->step || n->step->next != NEXT_BROWSER || !n->loopback) return -1;
    net_step *s = n->step;
    int r = oca_loopback_take(n->loopback, request, len, s->query, sizeof s->query);
    if (r == 1) s->browser_back = 1;
    else s->page_len = oca_loopback_page(n->loopback, s->page, sizeof s->page);
    return r;
}

size_t oca_net_step_page(oca_net *n, char *out, size_t cap) {
    if (!n || !n->step || !cap) return 0;
    size_t len = n->step->page_len < cap - 1 ? n->step->page_len : cap - 1;
    memcpy(out, n->step->page, len);
    out[len] = '\0';
    return len;
}

/* ---- lifecycle ---- */




/* A workspace known by its name, and how its server is found. */
typedef struct { const char *workspace; oca_net_finder finder; } net_named;

static oca_net *net_start(const char *workspace_key, const char *host, int port,
                         const char *token, const char *source_id, const char *invite, int device,
                         int reset, const oca_signin_result *result,
                         const char *store_path, ocp_secret *secret,
                         int pin_only, const unsigned char *published_pin,
                         oca_queue *to_ui, oca_queue *from_ui, int stepped, const net_named *named);

oca_net *oca_net_start_signin(const char *workspace_key, const char *host, int port,
                            const char *token, const char *source_id, const char *invite,
                            const char *store_path, ocp_secret *secret,
                            int pin_only, const unsigned char *published_pin,
                            oca_queue *to_ui, oca_queue *from_ui) {
    return net_start(workspace_key, host, port, token, source_id, invite, 0, 0, NULL, store_path, secret, pin_only,
                     published_pin, to_ui, from_ui, 0, NULL);
}

oca_net *oca_net_start_signin_result(const char *workspace_key, const char *host, int port,
                                   const oca_signin_result *result,
                                   const char *store_path, ocp_secret *secret,
                                   int pin_only, const unsigned char *published_pin,
                                   oca_queue *to_ui, oca_queue *from_ui) {
    if (!result || !result->token || !result->token[0] || !result->verifier || !result->source_id) return NULL;
    return net_start(workspace_key, host, port, "", result->source_id, NULL, 0, 0, result, store_path, secret,
                     pin_only, published_pin, to_ui, from_ui, 0, NULL);
}

oca_net *oca_net_start_reset(const char *workspace_key, const char *host, int port, const char *reset,
                           const char *store_path, ocp_secret *secret,
                           int pin_only, const unsigned char *published_pin,
                           oca_queue *to_ui, oca_queue *from_ui) {
    return net_start(workspace_key, host, port, "", OCW_SOURCE_ID_LOCAL, reset, 0, 1, NULL, store_path, secret,
                     pin_only, published_pin, to_ui, from_ui, 0, NULL);
}

oca_net *oca_net_start_named(const char *workspace_key, const char *workspace, oca_net_finder finder,
                             const char *store_path, ocp_secret *secret,
                             int pin_only, oca_queue *to_ui, oca_queue *from_ui) {
    net_named named = { workspace, finder };
    return net_start(workspace_key, "", 0, "", NULL, NULL, 0, 0, NULL, store_path, secret, pin_only, NULL,
                     to_ui, from_ui, 0, &named);
}

oca_net *oca_net_start_device(const char *workspace_key, const char *host, int port,
                            const char *store_path, ocp_secret *secret,
                            int pin_only, const unsigned char *published_pin,
                            oca_queue *to_ui, oca_queue *from_ui) {
    return net_start(workspace_key, host, port, "", OCW_SOURCE_ID_LOCAL, NULL, 1, 0, NULL, store_path, secret, pin_only,
                     published_pin, to_ui, from_ui, 0, NULL);
}

static oca_net *net_start(const char *workspace_key, const char *host, int port,
                         const char *token, const char *source_id, const char *invite, int device,
                         int reset, const oca_signin_result *result,
                         const char *store_path, ocp_secret *secret,
                         int pin_only, const unsigned char *published_pin,
                         oca_queue *to_ui, oca_queue *from_ui, int stepped, const net_named *named) {
    oca_net *n = calloc(1, sizeof *n);
    if (!n) return NULL;
    n->device = device;
    if (source_id) snprintf(n->signin_pref, sizeof n->signin_pref, "%s", source_id);
    if (invite && invite[0] && !(n->invite = strdup(invite))) { free(n); return NULL; }
    n->invite_reset = reset;
    if (workspace_key) snprintf(n->ws_key, sizeof n->ws_key, "%s", workspace_key);
    if (published_pin) { memcpy(n->published_pin, published_pin, OCN_TLS_FINGERPRINT_LEN);
                         n->have_published_pin = 1; }
    n->pin_only = pin_only;
    snprintf(n->host, sizeof n->host, "%s", host ? host : "127.0.0.1");
    n->port = port;
    if (named) { snprintf(n->find, sizeof n->find, "%s", named->workspace); n->finder = named->finder; }
    n->token = token ? strdup(token) : NULL;
    if (result) {
        /* Resuming a browser sign-in: the token is presented on the first
         * connection, with what the sign-in began with. */
        snprintf(n->source_id, sizeof n->source_id, "%s", result->source_id);
        snprintf(n->verifier, sizeof n->verifier, "%s", result->verifier);
        if (result->state) snprintf(n->oidc_state, sizeof n->oidc_state, "%s", result->state);
        n->oidc_token = strdup(result->token);
    }
    n->store_path = (store_path && store_path[0]) ? strdup(store_path) : NULL;
    n->secret = secret;
    snprintf(n->client_type, sizeof n->client_type, "%s", "tui");
    n->to_ui = to_ui;
    n->from_ui = from_ui;
    ocs_mutex_init(&n->accept_mu);
    oca_callsig_init(&n->calls);
    ocn_tls_session_init(&n->resume);
    if (stepped) {
        /* No thread: the loop's state waits here for oca_net_step. */
        n->step = calloc(1, sizeof *n->step);
        if (!n->step) {
            oca_callsig_destroy(&n->calls);
            ocn_tls_session_free(&n->resume);
            ocs_mutex_destroy(&n->accept_mu);
            free(n->oidc_token); free(n->token); free(n->invite); free(n->store_path); free(n); return NULL;
        }
        run_begin(n, &n->step->run);
        n->step->next = NEXT_AGAIN;
        return n;
    }
    if (ocs_thread_create(&n->thread, net_thread, n) != 0) {
        oca_callsig_destroy(&n->calls);
        ocn_tls_session_free(&n->resume);
        ocs_mutex_destroy(&n->accept_mu);
        free(n->token); free(n->invite); free(n->store_path); free(n); return NULL;
    }
    return n;
}

#ifdef OC_TEST_SEAMS
oca_net *oca_net_seam_start_stepped(const char *workspace_key, const char *host, int port,
                             const oca_signin_result *result, int device,
                             const char *store_path, ocp_secret *secret,
                             int pin_only, const unsigned char *published_pin,
                             oca_queue *to_ui, oca_queue *from_ui) {
    if (result && (!result->token || !result->token[0] || !result->verifier || !result->source_id)) return NULL;
    return net_start(workspace_key, host, port, "", device ? OCW_SOURCE_ID_LOCAL : result ? result->source_id : NULL,
                     NULL, device, 0, result, store_path, secret, pin_only, published_pin, to_ui, from_ui, 1, NULL);
}
#endif

void oca_net_set_call_media(oca_net *n, const occ_call_media *media, void *ctx) {
    if (n) oca_callsig_set_media(&n->calls, media, ctx);
}


void oca_net_cancel_signin(oca_net *n) { if (n) n->signin_cancel = 1; }

/* The page tunnel's thread: it carries the pages until it is stopped or ten
 * minutes pass. */
static void *page_thread(void *arg) {
    oca_net *n = arg;
    oca_loopback_serve(n->page_lb, 10 * 60 * 1000, &n->page_cancel);
    return NULL;
}

static void page_stop(oca_net *n) {
    if (n->page_running) {
        atomic_store(&n->page_cancel, 1);
        ocs_thread_join(n->page_th);
        n->page_running = 0;
    }
    oca_loopback_close(n->page_lb);
    n->page_lb = NULL;
}

int oca_net_pages_direct(oca_net *n) {
    if (!n) return 0;
    ocs_mutex_lock(&n->accept_mu);
    int direct = n->accepted && n->accepted_ca;
    ocs_mutex_unlock(&n->accept_mu);
    return direct;
}

int oca_net_open_page(oca_net *n, const char *page, const char *query, char *url, size_t cap) {
    if (!n || !page || !url) return -1;
    char path[600];
    int w = snprintf(path, sizeof path, "/%s%s%s", page, query && query[0] ? "?" : "", query ? query : "");
    if (w < 0 || (size_t)w >= sizeof path) return -1;
    ocs_mutex_lock(&n->accept_mu);
    int have = n->accepted, ca = n->accepted_ca;
    ocs_mutex_unlock(&n->accept_mu);
    if (!have) return -1;
    if (ca) return page_url(n, NULL, path, url, cap);
    page_stop(n);                                  /* one page tunnel at a time */
    n->page_lb = oca_loopback_open(NULL, 0);
    if (!n->page_lb || page_url(n, n->page_lb, path, url, cap) != 0) { page_stop(n); return -1; }
    atomic_store(&n->page_cancel, 0);
    if (ocs_thread_create(&n->page_th, page_thread, n) != 0) { page_stop(n); return -1; }
    n->page_running = 1;
    return 0;
}

void oca_net_trust_cert(oca_net *n, const unsigned char fp[OCN_TLS_FINGERPRINT_LEN]) {
    if (!n || !fp) return;
    memcpy(n->trust_fp, fp, OCN_TLS_FINGERPRINT_LEN);
    atomic_store(&n->trust_pending, 1);
}

void oca_net_reconnect(oca_net *n) {
    if (n) n->reconnect_now = 1;   /* the backoff loop polls this and retries at once */
}

void oca_net_set_client_type(oca_net *n, const char *client_type) {
    if (n && client_type && client_type[0])
        snprintf(n->client_type, sizeof n->client_type, "%s", client_type);
}

void oca_net_stop(oca_net *n) {
    if (!n) return;
    page_stop(n);
    /* Going on purpose: a serving thread takes the QUIT and says its goodbyes
     * before it is stopped. Stopped first, its loop ended before the QUIT was
     * read, and a goodbye written after the stop was refused, so the other side
     * of a call or an encrypted DM was never told. A second at most, on the
     * real clock: the goodbyes are a few frames on an open connection. */
    if (!n->step && n->serving) {
        oca_queue_push(n->from_ui, oca_cmd_new(OCA_CMD_QUIT));
        uint64_t until = ocs_clock_real_ns() + 1000000000ull;
        while (n->serving && !n->bye_said && ocs_clock_real_ns() < until) ocs_sleep_us(2000);
    }
    n->stop = 1;
    if (n->step) {
        /* What the thread does when stopped: the connection dropped, the loop
         * told so, and its state let go. */
        net_step *s = n->step;
        if (!s->done && (s->next == NEXT_SERVING || s->next == NEXT_PENDING)) {
            uint64_t until = 0;
            conn_close(n, &s->conn);
            (void)run_after(n, &s->run, RC_LOST, s->next == NEXT_SERVING, &until);
        }
        run_end(n, &s->run);
        free(s->mem.in);
        free(s->mem.out);
        free(s);
        n->step = NULL;
    } else {
        oca_queue_push(n->from_ui, oca_cmd_new(OCA_CMD_QUIT)); /* wake it promptly */
        ocs_thread_join(n->thread);
    }
    if (n->xq.active) oca_cmd_free(n->xq.active);
    for (size_t i = 0; i < n->xq.n; i++) oca_cmd_free(n->xq.q[i]);
    free(n->xq.q);
    free(n->xq.sent);
    oca_callsig_destroy(&n->calls);
    oca_pdm_free(&n->pdm);   /* every private DM's keys wiped */
    ocn_tls_session_free(&n->resume);
    signin_forget(n);
    device_forget(n);
    ocs_mutex_destroy(&n->accept_mu);
    free(n->token);
    free(n->store_path);
    free(n);
}
