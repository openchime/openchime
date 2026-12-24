/*
 * OpenChime network event loop. See netloop.h, dbwriter.h, tls.h, framebuf.h.
 *
 * This file is the loop's core: its connections and indexes, the outgoing
 * buffer, the turn statistics, the main loop, and the two dispatchers -- each
 * frame (drain_frames) and each of the writer's results (deliver_result_to) to
 * the handler that takes it. The handlers and the features' own code are in the
 * loop's parts, netloop.<part>.c, one per feature; what they share is in
 * netloop.priv.h.
 */

#include "ocd/netloop.priv.h"
#include "ocd/harness.h"

static void deliver_result_to(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
static void result_list_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
static void result_reply_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
static void result_reply_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
static int frame_release_notes_get(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p);

/* --- Allowed networks (REQ-192) ----------------------------------------------
 * With OPENCHIME_ALLOWED_NETWORKS set, the TLS port closes a client outside it
 * before any TLS or sign-in work: a direct peer at accept, a proxied one as soon
 * as its forwarder's header names it. The health port is never restricted, so a
 * platform's probe is never refused. Refusals are counted, and said at most once
 * a minute with how many and the last address, so a scan cannot flood the log. */
uint64_t ocd_nl_net_refused;          /* every refusal since start; atomic */

/* What the demo's sign-up page says beside the form: the terms, where
 * OPENCHIME_DEMO_TERMS_URL says (none: named without a link), and the minutes
 * to the nightly erase at 00:00 UTC, rounded up. */
const char *ocd_nl_demo_terms;   /* OPENCHIME_DEMO_TERMS_URL, published once at boot */

/* The names a passkey may be made for, and the one this request came to: set
 * per request by ocd_nl_on_web_page, read by the page handlers it calls. The names
 * change while the daemon runs (a name adopted from central or dropped), so
 * they are published as an immutable copy, swapped atomically; a replaced copy
 * is kept until exit, so a request reading it never reads freed memory. */
const char *ocd_nl_pk_names;

/* Call media (REQ-150/151, ARCH-18/73): the UDP socket the relay runs on and
 * the port it is bound to, set by ocd_netloop_set_audio before the loop runs;
 * udp_fd < 0 means no media endpoint, and calls are refused. The relay itself is
 * the loop's (relay.h), created when the loop starts, and the loop TAKES the
 * socket for its life and gives it back when it stops, so two loops in one
 * process never read one socket -- each would drop the other's participants'
 * packets as unknown. The silence interval is a test's knob, set from any thread
 * and applied on the loop's next tick. */
int      ocd_nl_audio_udp = -1;

uint16_t ocd_nl_audio_udp_port;

__thread uint16_t  ocd_nl_loop_udp_port;

/* The plaintext health port (ARCH-25), -1 for none. Read when a loop starts. */
static int g_health_port = -1;


uint64_t ocd_nl_seen_ms;

uint64_t ocd_nl_unauthed_ms;

/* Outbound push emitter (ARCH-85), NULL = push disabled. A managed box starts
 * it once its binding is claimed, which happens while the loop already serves
 * (ocd_netloop_set_ready), so it is published and read atomically. */
ocd_push *ocd_nl_push;

/* Release notes for the clients (release_notes.h, PROTOCOL.md §5.16r), NULL =
 * this box is not connected to the OpenChime services.
 *
 * Handed over, not just published: each loop holds the worker it uses
 * (ocd_nl_rn_held, its eventfd in the loop's epoll set as ocd_nl_rn_fd) and uses no
 * other, and moves to the current one at the top of its turn (ocd_nl_rn_sync). The
 * setter wakes the loops still holding the worker it replaced and returns
 * once none does, so the caller may stop that worker at once. Under ocd_nl_rn_mu:
 * ocd_nl_rn; ocd_nl_rn_holders, the loops holding ocd_nl_rn; and ocd_nl_rn_old_left, the loops
 * still holding the worker the last setter replaced. Every holder holds ocd_nl_rn
 * except during a handover, and handovers do not overlap (g_rn_set_mu). */
static pthread_mutex_t g_rn_set_mu = PTHREAD_MUTEX_INITIALIZER;

pthread_mutex_t ocd_nl_rn_mu = PTHREAD_MUTEX_INITIALIZER;

pthread_cond_t  ocd_nl_rn_cv = PTHREAD_COND_INITIALIZER;

unsigned ocd_nl_rn_holders, ocd_nl_rn_old_left;

static enroll_ident  g_enroll_slot;

static void  *g_ready_ctx;
static void (*g_ready)(void *ctx);   /* told once the loop's indexes are built */
static int netloop_serve(int port, ocn_tls_server *tls, ocd_dbwriter *dbw,
                         volatile sig_atomic_t *stop);

/* Link-unfurl worker (REQ-222, ARCH-105), NULL = unfurls disabled. */
ocd_unfurler *ocd_nl_unfurler;

/* Summaries are configured and coming up (the model fetched, checked, loaded):
 * offered meanwhile, their requests queued for the worker to take when it
 * starts. If they fail to come up, every waiting request is answered. */
int ocd_nl_sum_starting;

__thread int ocd_nl_rec_ep;

/* A test holds the recordings' worker to read a spool before it is made. */
int ocd_nl_callrec_held;

/* The workspace's address now: OPENCHIME_MANAGED_ADDRESS when set, else the name
 * a self-hosted daemon adopted from central's certificate (TLS.md, the `central`
 * source), else none. The adopted name is published as the passkey names are:
 * an immutable copy swapped atomically, replaced copies kept until exit. */
static const char *g_adopted;

__thread uint8_t *ocd_nl_enc;   /* OCW_MAX_FRAME_SIZE, the loop's own (see below) */

/* A SECOND such buffer, for the one frame that differs per recipient: a thread
 * reply carries whether the peer being written to is in the thread (REQ-061), so
 * the fan-out holds both encodings at once and sends whichever matches. Two
 * buffers rather than an encode per member, because the field is a boolean. */
__thread uint8_t *ocd_nl_enc_participant;

/* Scheduled-send sweep state (REQ-224, ARCH-102). `more` is set by the result
 * path when a send arrives with no connection behind it — that is one the sweep
 * fired, and there may be another right behind it. */
__thread uint64_t ocd_nl_last_sched_ms;

__thread int      ocd_nl_sched_more;

__thread uint64_t ocd_nl_next_conn_id = 1;

/* Attachment blob store + the upload size cap (ARCH-70). Set once at the top of
 * ocd_netloop_run; the loop is single-threaded so file-scope state is safe, as
 * with ocd_nl_enc/ocd_nl_next_conn_id. */
__thread ocd_blobstore *ocd_nl_blobs;

/* The summary worker (ARCH-116): NULL when summaries are off. */
ocd_sum_worker *ocd_nl_sum;

__thread ocd_export_worker *ocd_nl_export;

__thread ocd_tts_worker       *ocd_nl_tts;

__thread ocd_stt_worker       *ocd_nl_stt;

/* Storage maintenance (ARCH-78): policy, the last free-space sample, and when
 * the pass last ran. The sample is refreshed by the pass and read by the upload
 * admission check, so a refusal never costs a statvfs on the hot path. */
__thread ocd_storage_policy ocd_nl_spol;

__thread ocd_storage_stats  ocd_nl_sstat;

__thread uint64_t          ocd_nl_last_maint_ms;

__thread char              ocd_nl_blob_dir[1024];

__thread uint64_t      ocd_nl_max_attach = OCW_MAX_ATTACHMENT_SIZE;

__thread uint64_t      ocd_nl_max_video  = 0;   /* OPENCHIME_MAX_VIDEO_SIZE, set at startup (REQ-164) */

uint64_t ocd_nl_device_ttl_ms;

unsigned ocd_nl_device_interval_s;

void ocd_netloop_set_device_ttl_ms(uint64_t ms) { __atomic_store_n(&ocd_nl_device_ttl_ms, ms, __ATOMIC_RELAXED); }

/* The loop's time: the one clock (ocs/clock.h), which a test holds and moves. */
uint64_t ocd_nl_now_ms(void) { return ocs_clock_wall_ms(); }

ocd_netloop_stats ocd_nl_stats;

static uint64_t mono_us(void) {
    return ocs_clock_real_ns() / 1000u;                 /* how long a turn really took */
}

static void stats_turn(uint64_t us) {
    __atomic_add_fetch(&ocd_nl_stats.turns, 1, __ATOMIC_RELAXED);
    uint64_t mx = __atomic_load_n(&ocd_nl_stats.turn_max_us, __ATOMIC_RELAXED);
    if (us > mx) __atomic_store_n(&ocd_nl_stats.turn_max_us, us, __ATOMIC_RELAXED);
}

void ocd_netloop_stats_get(ocd_netloop_stats *out) {
    out->turns       = __atomic_load_n(&ocd_nl_stats.turns, __ATOMIC_RELAXED);
    out->turn_max_us = __atomic_load_n(&ocd_nl_stats.turn_max_us, __ATOMIC_RELAXED);
    out->results     = __atomic_load_n(&ocd_nl_stats.results, __ATOMIC_RELAXED);
    ocd_ioloop_read_stats(&out->bytes_read, &out->turn_read_max);   /* the I/O threads count what they read */
    out->live_visits   = __atomic_load_n(&ocd_nl_stats.live_visits, __ATOMIC_RELAXED);
}

void ocd_netloop_stats_reset(void) {
    __atomic_store_n(&ocd_nl_stats.turns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&ocd_nl_stats.turn_max_us, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&ocd_nl_stats.results, 0, __ATOMIC_RELAXED);
    ocd_ioloop_read_stats_reset();
    __atomic_store_n(&ocd_nl_stats.live_visits, 0, __ATOMIC_RELAXED);
}

static int set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    return (fl < 0) ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

/* A wire slice as a heap C string, empty rather than NULL for an absent value.
 * An empty string is what the profile columns want: the caller cleared the
 * field, which is a thing they did, and binding NULL would instead leave the
 * old value in place on an UPDATE that names the column. */
char *ocd_nl_slice_dup(ocw_slice s) {
    return s.len ? strndup((const char *)s.ptr, s.len) : strdup("");
}

/* A frame for a connection whose backfill is still replaying: held behind it. */
static int defer_append(conn *c, const uint8_t *buf, size_t len) {
    if (c->dq_len + len > MAX_OUT_BUFFER) return -1;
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

int ocd_nl_out_append(conn *c, const uint8_t *buf, size_t len) {
    if ((c->bf_n || c->dq_len) && !c->bf_pumping) return defer_append(c, buf, len);
    if (c->out_sent > 0) {                       /* drop the already-sent prefix */
        size_t rem = c->out_len - c->out_sent;
        if (rem) memmove(c->out, c->out + c->out_sent, rem);
        c->out_len = rem;
        c->out_sent = 0;
    }
    /* Bound the backlog -- what is staged here and what waits on the I/O thread
     * together: a stuck or malicious reader cannot grow it without limit. Over
     * the cap, fail; ocd_nl_send_bytes then drops the connection. */
    if (c->out_len + len + (c->sent_total - c->written_total) > MAX_OUT_BUFFER) return -1;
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
 * over NETLOOP_MAX_FD whether ten people were connected or four thousand.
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
__thread ocd_idmap ocd_nl_by_id;

__thread ocd_idmap ocd_nl_by_user;

__thread conn   **ocd_nl_live;

__thread size_t   ocd_nl_nlive;

/* A walk of every connection that something arriving causes -- a fan-out, a
 * newcomer's snapshot -- goes through LIVE_EACH, which counts the connections it
 * will examine (the stats' live_visits), so a test can hold an event to the walks
 * it should make, by count rather than by time (ARCH-22). The sweeps that run on
 * every turn whatever arrives walk the list plainly. */
void ocd_nl_live_note_walk(void) { __atomic_add_fetch(&ocd_nl_stats.live_visits, ocd_nl_nlive, __ATOMIC_RELAXED); }

void ocd_nl_live_compact(void) {
    size_t k = 0;
    for (size_t i = 0; i < ocd_nl_nlive; i++)
        if (ocd_nl_live[i]) { ocd_nl_live[k] = ocd_nl_live[i]; ocd_nl_live[k]->live_idx = k; k++; }
    ocd_nl_nlive = k;
}

/* Called only from accept, never inside a walk, which is what makes compacting
 * here safe. There are at most NETLOOP_MAX_FD connections, so a compacted
 * list always has room. */
static __thread ocd_netloop_view *g_view;   /* this loop's, or NULL (netloop.h) */

int ocd_nl_index_add(conn *c) {
    if (ocd_nl_nlive == LIVE_CAP) ocd_nl_live_compact();
    if (ocd_nl_nlive == LIVE_CAP || ocd_idmap_put(&ocd_nl_by_id, c->conn_id, c) != 0) return -1;
    c->live_idx = ocd_nl_nlive;
    ocd_nl_live[ocd_nl_nlive++] = c;
    ocd_nl_src_count_add(c);
    if (g_view) __atomic_add_fetch(&g_view->open_conns, 1, __ATOMIC_RELEASE);
    return 0;
}

conn *ocd_nl_user_head(uint64_t uid) { return ocd_idmap_get(&ocd_nl_by_user, uid); }

void ocd_nl_user_unlink(conn *c) {
    if (!c->u_linked) return;
    if (c->u_prev) c->u_prev->u_next = c->u_next;
    else if (c->u_next) ocd_idmap_put(&ocd_nl_by_user, c->user_id, c->u_next);
    else ocd_idmap_del(&ocd_nl_by_user, c->user_id);
    if (c->u_next) c->u_next->u_prev = c->u_prev;
    c->u_next = c->u_prev = NULL;
    c->u_linked = 0;
}

void ocd_nl_user_link(conn *c) {
    if (c->u_linked) return;
    conn *head = ocd_nl_user_head(c->user_id);
    c->u_prev = NULL;
    c->u_next = head;
    if (head) head->u_prev = c;
    if (ocd_idmap_put(&ocd_nl_by_user, c->user_id, c) != 0) {   /* cannot happen: fewer users than slots */
        if (head) head->u_prev = NULL;
        c->u_next = NULL;
        return;
    }
    c->u_linked = 1;
}

static void index_remove(conn *c) {
    if (g_view) __atomic_sub_fetch(&g_view->open_conns, 1, __ATOMIC_RELEASE);
    ocd_nl_src_count_del(c);
    ocd_nl_user_unlink(c);
    ocd_idmap_del(&ocd_nl_by_id, c->conn_id);
    if (c->live_idx < ocd_nl_nlive && ocd_nl_live[c->live_idx] == c) ocd_nl_live[c->live_idx] = NULL;
}

static __thread ocd_ioloop *g_io;                 /* this loop's I/O threads */

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
void ocd_nl_io_settle_harness(conn *c) { c->io_settle = ocd_ioloop_settle_harness(g_io); }
int ocd_nl_io_settled_harness(const conn *c) {
    while (ocd_nl_relay && ocd_relay_on_readable(ocd_nl_relay, RELAY_BUDGET)) {}
    return ocd_ioloop_settled_harness(g_io, c->io_settle);
}
#endif

/* Hand what is staged to the connection's I/O thread, which writes it in order
 * after everything handed before. 1, or -1 if it could not be handed over. */
int ocd_nl_flush_out(conn *c) {
    size_t n = c->out_len - c->out_sent;
    if (n) {
        if (ocd_nl_seam) {
            if (ocd_nl_seam_capture(c, c->out + c->out_sent, n) != 0) return -1;
        } else
        if (ocd_ioloop_send(g_io, c->conn_id, c->fd, c->out + c->out_sent, n, 0) != 0) return -1;
        c->sent_total += n;
    }
    c->out_len = c->out_sent = 0;
    return 1;
}

/* Bytes waiting to be written: staged here, and with the I/O thread. */
size_t ocd_nl_pending_out(const conn *c) {
    return (c->out_len - c->out_sent) + (size_t)(c->sent_total - c->written_total);
}

/* Reading follows the drain: while a blob job is in flight the connection is
 * not read, so a client cannot outrun the store (ARCH-69). The I/O thread is
 * told when that changes. */
void ocd_nl_update_interest(int ep, conn *c) {
    (void)ep;
    int want = c->xfer.in_flight || ocd_nl_webapi_hold(c) ? 1 : 0;
    if (want == c->read_paused || c->state != CONN_ESTABLISHED) return;
    if (!ocd_nl_seam)
    ocd_ioloop_pause(g_io, c->conn_id, c->fd, want);
    c->read_paused = want;
}

/* Write `buf` to every connection `uid` holds but the one `except_conn` names. */
void ocd_nl_send_to_user(int ep, conn **conns, uint64_t uid, uint64_t except_conn,
                         const uint8_t *buf, size_t len) {
    for (conn *c = ocd_nl_user_head(uid), *next; c; c = next) {
        next = c->u_next;
        if (c->conn_id != except_conn) ocd_nl_send_bytes(ep, conns, c->fd, buf, len);
    }
}

/* Write `buf` to every authenticated connection. */
void ocd_nl_send_to_all_authed(int ep, conn **conns, const uint8_t *buf, size_t len) {
    LIVE_EACH(i)
        if (ocd_nl_live[i] && ocd_nl_live[i]->authed) ocd_nl_send_bytes(ep, conns, ocd_nl_live[i]->fd, buf, len);
}

void ocd_nl_conn_close(int ep, conn **conns, int fd) {
    conn *c = conns[fd];
    if (!c) return;
    uint64_t uid = c->user_id;
    uint64_t cid = c->conn_id;
    int was_authed = c->authed;
    if (c->busy) ocd_activity_end(OCD_BUSY_SESSIONS);
    ocd_nl_xfer_reset(&c->xfer);
    ocd_nl_export_drop_waiters(cid);
    ocd_nl_tts_drop_waiters(cid);
    free(c->stt_up.pcm);
    ocd_nl_stt_drop_conn(cid);
    index_remove(c);
    for (int i = 0; i < c->bf_n; i++) ocd_dbres_free(c->bf[i]);
    free(c->dq);
    if (c->web) { ocx_e2e_wipe(c->web, sizeof *c->web); free(c->web); }
    ocd_nl_mcp_req_free(c->mcp);
    ocd_nl_webapi_req_free(c->wa);
    c->wa = NULL;
    free(c->apphook);
    c->apphook = NULL;
    ocd_nl_oa_req_free(c->oa);
    ocd_nl_widget_req_free(c->wg);
    c->wg = NULL;
    if (c->app_ws) ocd_nl_appsock_closed(c);
    ocd_nl_app_up_free(c);
    ocd_nl_flush_out(c);   /* what was staged goes, if the socket takes it now */
    if (ocd_nl_seam) ocd_nl_seam_closed(c);
    else
    ocd_ioloop_close(g_io, c->conn_id, fd);
    for (ocd_io_event *e = c->fq_head, *n; e; e = n) { n = e->next; ocd_io_event_free(e); }
    ocd_io_event_free(c->fq_cur);
    free(c->out);
    free(c);
    conns[fd] = NULL;
    if (was_authed) ocd_nl_presence_offline_if_gone(ep, conns, uid);
    ocd_nl_call_conn_closed(ep, conns, cid);   /* leave any call; roster remaining (REQ-152) */
    if (was_authed) ocd_nl_sum_conn_closed(cid);
    if (was_authed) ocd_nl_pdm_conn_closed(ep, conns, cid, uid);
}

conn *ocd_nl_find_by_id(conn **conns, uint64_t id) {
    (void)conns;
    return ocd_idmap_get(&ocd_nl_by_id, id);
}

/* SEND_RATE_LIMITED for a frame that is not a send: `context` is the id it
 * named (big-endian, as EDIT_ERR carries one), 0 for none. */
int ocd_nl_reject_rate(conn *c, uint64_t id, const char *why) {
    uint8_t tmp[96], ctxb[8]; ocw_wbuf w; ocw_wbuf_init(&w, tmp, sizeof tmp);
    for (int i = 0; i < 8; i++) ctxb[i] = (uint8_t)(id >> (56 - 8 * i));
    ocw_slice ctx = { ctxb, id ? 8u : 0u };
    ocw_error e = { OCW_ERR_SEND_RATE_LIMITED, 0, ctx, ocw_slice_str(why) };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    return ocd_nl_out_append(c, tmp, w.len);
}

/* Dispatch every buffered frame. Returns 0 to keep the connection, -1 to close.
 * AUTH/SEND become jobs for the DB writer; their replies arrive asynchronously
 * via ocd_nl_deliver_result. */
int ocd_nl_drain_frames(int ep, conn **conns, conn *c, ocd_dbwriter *dbw) {
    const uint8_t *frame; size_t flen;
    for (;;) {
        /* A blob job is with a worker: leave the remaining frames buffered and
         * stop reading (ocd_nl_update_interest drops EPOLLIN). The completion handler
         * calls back in here. */
        if (c->xfer.in_flight) return 0;
        if (!c->fq_head) return 0;
        ocd_io_event_free(c->fq_cur);          /* the previous frame is done with */
        c->fq_cur = c->fq_head;
        c->fq_head = c->fq_cur->next;
        if (!c->fq_head) c->fq_tail = NULL;
        c->fq_cur->next = NULL;
        frame = c->fq_cur->data; flen = c->fq_cur->len;

        ocw_header hdr; ocw_rbuf p;
        if (ocw_parse_frame(frame, flen, &hdr, &p) != OCW_OK) return -1;
        if (c->authed) c->used = 1;   /* the session is in use (ocd_nl_sessions_seen) */

        if (!c->did_hello) {
            if (hdr.msg_type != OCW_MSG_HELLO) {
                /* The specification reserves a reason for this and the daemon
                 * used to close the socket with nothing written, which tells a
                 * third-party implementer only that something went wrong. It is
                 * a REJECT rather than an ERROR because no version has been
                 * negotiated yet: REJECT is frozen at version 1 (§3), so it is
                 * the only frame we can be sure this peer can read. */
                uint8_t rbuf[128]; ocw_wbuf rw; ocw_wbuf_init(&rw, rbuf, sizeof rbuf);
                ocw_reject rej = { OCW_ERR_UNEXPECTED_MSG_TYPE,
                                  ocw_slice_str("first frame must be HELLO") };
                ocw_encode_reject(&rw, &rej);
                ocd_nl_out_append(c, rbuf, rw.len);
                return -1;
            }
            c->did_hello = 1;
            if (ocd_nl_handle_hello(c, &p, dbw) < 0) return -1;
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
            uint8_t ebuf[128]; ocw_wbuf ew; ocw_wbuf_init(&ew, ebuf, sizeof ebuf);
            ocw_error err = { OCW_ERR_VERSION_MISMATCH, 1, ocw_slice_str("frame"),
                             ocw_slice_str("frame version is not the negotiated one") };
            ocw_encode_error(&ew, c->version, &err);
            ocd_nl_out_append(c, ebuf, ew.len);
            return -1;
        }

        if (!c->authed) {
            if (hdr.msg_type == OCW_MSG_AUTH) {
                ocw_auth a;
                if (ocw_decode_auth(&p, &a) != OCW_OK) return -1;
                /* A password is typed into the daemon's own pages, never sent in
                 * a frame (AUTH.md §8.10): the local method has no frame form. */
                if (a.method == OCW_AUTH_LOCAL) {
                    uint8_t ebuf[160]; ocw_wbuf ew; ocw_wbuf_init(&ew, ebuf, sizeof ebuf);
                    ocw_error err = { OCW_ERR_AUTH_SOURCE_UNAVAILABLE, 1, ocw_slice_str("auth"),
                                     ocw_slice_str("a password is taken on the sign-in page, not in a frame") };
                    ocw_encode_error(&ew, c->version, &err);
                    ocd_nl_out_append(c, ebuf, ew.len);
                    return -1;
                }
                int di = a.method == OCW_AUTH_OIDC ? ocd_nl_direct_index(a.source.ptr, a.source.len) : -1;
                if (di >= 0) { ocd_nl_handle_auth_direct(c, &a, di, dbw); continue; }
                ocd_job *j = ocd_job_new(OCD_JOB_AUTH, c->conn_id);
                if (!j) return -1;
                j->method = a.method;
                memcpy(j->source, c->source, sizeof j->source);
                if (a.source.len < sizeof j->auth_source) {
                    memcpy(j->auth_source, a.source.ptr, a.source.len);
                    j->auth_source[a.source.len] = '\0';
                }
                if (ocd_job_set_token(j, a.credential.ptr, a.credential.len) != 0) return -1;
                if (a.proof.len && ocd_job_set_proof(j, a.proof.ptr, a.proof.len) != 0) return -1;
                ocd_dbwriter_submit(dbw, j);
                continue;
            }
            if (hdr.msg_type == OCW_MSG_AUTH_DEVICE_BEGIN) {
                ocw_auth_device_begin b;
                if (ocw_decode_auth_device_begin(&p, &b) != OCW_OK) return -1;
                ocd_nl_handle_device_begin(c, &b, dbw);
                continue;
            }
            if (hdr.msg_type == OCW_MSG_AUTH_DEVICE_POLL) {
                ocw_auth_device_poll dp;
                if (ocw_decode_auth_device_poll(&p, &dp) != OCW_OK) return -1;
                ocd_nl_handle_device_poll(c, &dp);
                continue;
            }
            if (hdr.msg_type == OCW_MSG_AUTH_BEGIN) {
                ocw_auth_begin b;
                if (ocw_decode_auth_begin(&p, &b) != OCW_OK) return -1;
                ocd_nl_handle_auth_begin(c, &b, dbw);
                continue;
            }
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
            if (hdr.msg_type == OCW_MSG_CLOCK_ADVANCE && ocd_config_get()->dev.test_hooks) {
                int rc = ocd_nl_frame_clock_advance_harness(ep, conns, c, dbw, p);
                if (rc == FRAME_NEXT) continue;
                return rc;
            }
#endif
            /* A messaging frame before AUTH is a fatal protocol error. */
            ocw_wbuf w; uint8_t tmp[64];
            ocw_wbuf_init(&w, tmp, sizeof tmp);
            ocw_error e = { OCW_ERR_AUTH_REQUIRED, 1, { NULL, 0 }, ocw_slice_str("auth required") };
            ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
            ocd_nl_out_append(c, tmp, w.len);
            return -1;
        }

        if (hdr.msg_type == OCW_MSG_SEND) {
            int rc = ocd_nl_frame_send(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_EDIT) {
            int rc = ocd_nl_frame_edit(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_RECAP_SET) {
            int rc = ocd_nl_frame_recap_set(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SUMMARIZE) {
            int rc = ocd_nl_frame_summarize(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SUMMARY_DETACH || hdr.msg_type == OCW_MSG_SUMMARY_CANCEL) {
            int rc = ocd_nl_frame_summary_detach(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SUMMARY_OPEN || hdr.msg_type == OCW_MSG_SUMMARY_DISMISS) {
            int rc = ocd_nl_frame_summary_open(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_RESTORE) {
            int rc = ocd_nl_frame_restore(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_DELETE) {
            int rc = ocd_nl_frame_delete(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CREATE_SEARCH_CHANNEL) {
            int rc = ocd_nl_frame_create_search_channel(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_SEARCH_QUERY) {
            int rc = ocd_nl_frame_set_search_query(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CREATE_CHANNEL) {
            int rc = ocd_nl_frame_create_channel(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_CHANNELS) {
            int rc = ocd_nl_frame_list_channels(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CHANNEL_VISITED) {
            int rc = ocd_nl_frame_channel_visited(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_JOIN_CHANNEL || hdr.msg_type == OCW_MSG_LEAVE_CHANNEL) {
            int rc = ocd_nl_frame_join_channel(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_INVITE_TO_CHANNEL || hdr.msg_type == OCW_MSG_REMOVE_FROM_CHANNEL) {
            int rc = ocd_nl_frame_invite_to_channel(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_OPEN_DM) {
            int rc = ocd_nl_frame_open_dm(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_USERS) {
            int rc = ocd_nl_frame_list_users(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_ROLE) {
            int rc = ocd_nl_frame_set_role(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_INVITE_USER) {
            int rc = ocd_nl_frame_invite_user(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_REVOKE_SESSION) {
            int rc = ocd_nl_frame_revoke_session(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_GET_PROFILE) {
            int rc = ocd_nl_frame_get_profile(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_ENABLE_USER) {
            int rc = ocd_nl_frame_enable_user(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_RESET_CREDENTIAL) {
            int rc = ocd_nl_frame_reset_credential(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_DEACTIVATE_SELF) {
            int rc = ocd_nl_frame_deactivate_self(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_REMOVE_USER) {
            int rc = ocd_nl_frame_remove_user(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_REACT) {
            int rc = ocd_nl_frame_react(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_REACTIONS) {
            int rc = ocd_nl_frame_list_reactions(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_POST_POLL) {
            int rc = ocd_nl_frame_post_poll(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_VOTE) {
            int rc = ocd_nl_frame_vote(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_TODO_ADD || hdr.msg_type == OCW_MSG_TODO_MARK ||
            hdr.msg_type == OCW_MSG_TODO_RENAME) {
            int rc = ocd_nl_frame_todo_add(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_EDIT_POLL) {
            int rc = ocd_nl_frame_edit_poll(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_POLL_VOTERS) {
            int rc = ocd_nl_frame_list_poll_voters(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_BOOKMARKS || hdr.msg_type == OCW_MSG_SET_BOOKMARK ||
            hdr.msg_type == OCW_MSG_REMOVE_BOOKMARK || hdr.msg_type == OCW_MSG_MOVE_BOOKMARK) {
            int rc = ocd_nl_frame_bookmarks(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_PROPOSE_DM_CONVERSION || hdr.msg_type == OCW_MSG_ANSWER_DM_CONVERSION ||
            hdr.msg_type == OCW_MSG_WITHDRAW_DM_CONVERSION) {
            int rc = ocd_nl_frame_dm_conversion(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_PIN) {
            int rc = ocd_nl_frame_pin(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_PINS) {
            int rc = ocd_nl_frame_list_pins(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CHANNEL_ADD_MANAGER || hdr.msg_type == OCW_MSG_CHANNEL_REMOVE_MANAGER) {
            int rc = ocd_nl_frame_channel_add_manager(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_UPDATE_CHANNEL) {
            int rc = ocd_nl_frame_update_channel(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_TODO) {
            int rc = ocd_nl_frame_set_todo(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_EDIT_SNIPPET) {
            int rc = ocd_nl_frame_edit_snippet(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SAVE_ITEM) {
            int rc = ocd_nl_frame_save_item(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_COLLAPSED) {
            int rc = ocd_nl_frame_set_collapsed(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_MOVE_MESSAGE) {   /* REQ-053 */
            int rc = ocd_nl_frame_move_message(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_ATTACH_MEDIA_SET) {
            int rc = ocd_nl_frame_attach_media_set(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_ALT_TEXT) {
            int rc = ocd_nl_frame_set_alt_text(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_SAVED) {
            int rc = ocd_nl_frame_list_saved(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_ACTIVITY) {
            int rc = ocd_nl_frame_list_activity(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_MEMBERS) {
            int rc = ocd_nl_frame_list_members(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_CHANNEL_FEEDS || hdr.msg_type == OCW_MSG_SET_CHANNEL_FEED) {
            int rc = ocd_nl_frame_channel_feeds(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_FILES) {
            int rc = ocd_nl_frame_list_files(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_FILE_FOLDERS || hdr.msg_type == OCW_MSG_SET_FILE_FOLDER ||
            hdr.msg_type == OCW_MSG_FILE_FOLDER_ITEM) {
            int rc = ocd_nl_frame_file_folders(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_MAIL_ADDRESS || hdr.msg_type == OCW_MSG_OPEN_EMAIL_CONVERSATION) {
            int rc = hdr.msg_type == OCW_MSG_MAIL_ADDRESS ? ocd_nl_frame_mail_address(ep, conns, c, dbw, frame, flen, hdr, p)
                                                          : ocd_nl_frame_open_email_conversation(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_EMAIL_PREFS) {
            int rc = ocd_nl_frame_set_email_prefs(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_GET_SIDEBAR_SUGGESTIONS) {
            int rc = ocd_nl_frame_sidebar_suggestions(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_FILE_ACCESS) {
            int rc = ocd_nl_frame_file_access(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SEND_REPLY) {
            int rc = ocd_nl_frame_send_reply(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_THREAD) {
            int rc = ocd_nl_frame_list_thread(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SEARCH) {
            int rc = ocd_nl_frame_search(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_PRESENCE) {
            int rc = ocd_nl_frame_set_presence(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_TYPING) {
            int rc = ocd_nl_frame_typing(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CLIENT_ACK) {
            int rc = ocd_nl_frame_client_ack(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LOGOUT) {
            int rc = ocd_nl_frame_logout(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_HISTORY_AROUND) {
            int rc = ocd_nl_frame_history_around(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_FIND_AT_TIME) {
            int rc = ocd_nl_frame_find_at_time(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_HISTORY_REQUEST) {
            int rc = ocd_nl_frame_history_request(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_BACKFILL_REQUEST) {
            int rc = ocd_nl_frame_backfill_request(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CREATE_WEBHOOK) {
            int rc = ocd_nl_frame_create_webhook(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_INVITES) {
            int rc = ocd_nl_frame_list_invites(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_REVOKE_INVITE) {
            int rc = ocd_nl_frame_revoke_invite(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_EMOJI) {
            int rc = ocd_nl_frame_list_emoji(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_ADD_EMOJI) {
            int rc = ocd_nl_frame_add_emoji(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_RENAME_EMOJI) {
            int rc = ocd_nl_frame_rename_emoji(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_DELETE_EMOJI) {
            int rc = ocd_nl_frame_delete_emoji(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_GROUPS) {
            int rc = ocd_nl_frame_list_groups(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CREATE_GROUP || hdr.msg_type == OCW_MSG_UPDATE_GROUP) {
            int rc = ocd_nl_frame_create_group(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_DELETE_GROUP) {
            int rc = ocd_nl_frame_delete_group(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_GROUP_ADD_MEMBERS || hdr.msg_type == OCW_MSG_GROUP_REMOVE_MEMBERS) {
            int rc = ocd_nl_frame_group_add_members(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CHANNEL_ADD_GROUP || hdr.msg_type == OCW_MSG_CHANNEL_REMOVE_GROUP) {
            int rc = ocd_nl_frame_channel_add_group(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_ADD_TO_DM) {
            int rc = ocd_nl_frame_add_to_dm(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_OPEN_GROUP_DM) {
            int rc = ocd_nl_frame_open_group_dm(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_AVATAR) {
            int rc = ocd_nl_frame_set_avatar(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_NOTIFY_DEFAULT) {
            int rc = ocd_nl_frame_set_notify_default(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_GET_CHANNEL_DESCRIPTION) {
            int rc = ocd_nl_frame_get_channel_description(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_GET_CHANNEL_INFO) {
            int rc = ocd_nl_frame_get_channel_info(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_MARK_ALL_READ) {
            int rc = ocd_nl_frame_mark_all_read(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_SESSIONS) {
            int rc = ocd_nl_frame_list_sessions(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_FILE_CHANNELS) {
            int rc = ocd_nl_frame_list_file_channels(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_STATUS) {
            int rc = ocd_nl_frame_set_status(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_PROFILE) {
            int rc = ocd_nl_frame_set_profile(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_LINKIFIER) {
            int rc = ocd_nl_frame_set_linkifier(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_PROFILE_FIELD) {
            int rc = ocd_nl_frame_set_profile_field(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_PROFILE_FIELD_VALUE) {
            int rc = ocd_nl_frame_set_profile_field_value(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_OUT_OF_OFFICE) {
            int rc = ocd_nl_frame_set_out_of_office(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_CLOSED) {
            int rc = ocd_nl_frame_set_closed(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_MUTE) {
            int rc = ocd_nl_frame_set_mute(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_READ_CURSOR) {
            int rc = ocd_nl_frame_set_read_cursor(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_WEBHOOK_STATE) {
            int rc = ocd_nl_frame_set_webhook_state(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_ROTATE_WEBHOOK) {
            int rc = ocd_nl_frame_rotate_webhook(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_GET_MESSAGE_VERSIONS) {
            int rc = ocd_nl_frame_message_versions(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_REMINDER) {
            int rc = ocd_nl_frame_set_reminder(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_DELETED_FILES || hdr.msg_type == OCW_MSG_RESTORE_FILE) {
            int rc = ocd_nl_frame_deleted_files(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_WEBHOOKS) {
            int rc = ocd_nl_frame_list_webhooks(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        /* Outgoing webhooks (docs/details/WEBHOOKS.md): an owner's or an
         * admin's, which the writer checks. A creation is checked by the
         * writer, then its endpoint by the worker, and saved only after. */
        if (hdr.msg_type == OCW_MSG_CREATE_OUTGOING_WEBHOOK || hdr.msg_type == OCW_MSG_LIST_OUTGOING_WEBHOOKS ||
            hdr.msg_type == OCW_MSG_SET_OUTGOING_WEBHOOK || hdr.msg_type == OCW_MSG_DELETE_OUTGOING_WEBHOOK) {
            int rc = ocd_nl_frame_create_outgoing_webhook(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        /* Apps (docs/details/APPS.md §9): an owner's or an admin's, which the
         * writer checks; an install's secrets go back to this connection alone. */
        if (hdr.msg_type == OCW_MSG_APP_COMMANDS_GET || hdr.msg_type == OCW_MSG_APP_RUN || hdr.msg_type == OCW_MSG_APP_ACTION ||
            hdr.msg_type == OCW_MSG_APP_VIEW_SUBMIT || hdr.msg_type == OCW_MSG_APP_HOME_GET ||
            hdr.msg_type == OCW_MSG_APP_OPTIONS_GET) {
            int rc = ocd_nl_frame_app_commands(ep, conns, c, dbw, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if ((hdr.msg_type >= OCW_MSG_APP_UPLOAD && hdr.msg_type <= OCW_MSG_APP_CODE_INFO) ||
            (hdr.msg_type >= OCW_MSG_SET_APP_SECRET && hdr.msg_type <= OCW_MSG_APP_LINK_REVOKE) ||
            hdr.msg_type == OCW_MSG_ROTATE_APP_CLIENT_SECRET || hdr.msg_type == OCW_MSG_APP_GRANTS_GET ||
            hdr.msg_type == OCW_MSG_APP_GRANT_REVOKE) {
            int rc = ocd_nl_frame_app(ep, conns, c, dbw, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        /* Agents and their tokens (docs/details/MCP.md §3.1): an owner's or an
         * admin's, which the writer checks; the token goes back to this
         * connection alone. */
        if (hdr.msg_type == OCW_MSG_CREATE_AGENT || hdr.msg_type == OCW_MSG_MINT_AGENT_TOKEN ||
            hdr.msg_type == OCW_MSG_REMOVE_AGENT || hdr.msg_type == OCW_MSG_LIST_AGENT_TOKENS ||
            hdr.msg_type == OCW_MSG_REVOKE_AGENT_TOKEN) {
            int rc = ocd_nl_frame_create_agent(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        /* A person's AI clients (AUTH.md §8.13): the writer checks who may;
         * while the setting is off, nothing is asked of it. */
        if (hdr.msg_type == OCW_MSG_CONNECTION_CODE || hdr.msg_type == OCW_MSG_CONNECTION_DECIDE ||
            hdr.msg_type == OCW_MSG_LIST_CONNECTIONS || hdr.msg_type == OCW_MSG_REVOKE_CONNECTION) {
            int rc = ocd_nl_frame_connection_code(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_DELETE_WEBHOOK) {
            int rc = ocd_nl_frame_delete_webhook(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_NOTIFY_PREF) {
            int rc = ocd_nl_frame_set_notify_pref(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_CHANNEL_THREAD_FOLLOW) {
            int rc = ocd_nl_frame_set_channel_thread_follow(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_SCHEDULE) {
            int rc = ocd_nl_frame_set_schedule(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_THREADS) {
            int rc = ocd_nl_frame_list_threads(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_THREAD_FOLLOW) {
            int rc = ocd_nl_frame_set_thread_follow(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_MARK_THREAD_READ) {
            int rc = ocd_nl_frame_mark_thread_read(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_KEYWORDS) {
            int rc = ocd_nl_frame_set_keywords(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_SEARCH_EXCLUDE) {
            int rc = ocd_nl_frame_set_search_exclude(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_USER_MUTE) {
            int rc = ocd_nl_frame_set_user_mute(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_BLOCK) {
            int rc = ocd_nl_frame_set_block(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_DM_PRIVACY) {
            int rc = ocd_nl_frame_set_dm_privacy(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_BLOCKS) {
            int rc = ocd_nl_frame_list_blocks(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_PRIORITY) {
            int rc = ocd_nl_frame_set_priority(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_READ_RECEIPTS) {
            int rc = ocd_nl_frame_read_receipts(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_TZ_OFFSET) {
            int rc = ocd_nl_frame_set_tz_offset(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_SNOOZE) {
            int rc = ocd_nl_frame_set_snooze(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_REGISTER_DEVICE_TOKEN) {
            int rc = ocd_nl_frame_register_device_token(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_UNREGISTER_DEVICE_TOKEN) {
            int rc = ocd_nl_frame_unregister_device_token(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_NOTIFY_PREFS) {
            int rc = ocd_nl_frame_list_notify_prefs(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SCHEDULE_MESSAGE) {
            int rc = ocd_nl_frame_schedule_message(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_SCHEDULED) {
            int rc = ocd_nl_frame_list_scheduled(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CANCEL_SCHEDULED) {
            int rc = ocd_nl_frame_cancel_scheduled(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_UPDATE_SCHEDULED) {
            int rc = ocd_nl_frame_update_scheduled(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_DRAFT) {
            int rc = ocd_nl_frame_set_draft(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_DRAFTS) {
            int rc = ocd_nl_frame_list_drafts(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_CLIENT_SETTING) {
            int rc = ocd_nl_frame_set_client_setting(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_LIST_CLIENT_SETTINGS) {
            int rc = ocd_nl_frame_list_client_settings(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_EMAIL) {
            int rc = ocd_nl_frame_set_email(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_SET_DISPLAY_NAME) {
            int rc = ocd_nl_frame_set_display_name(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_PDM_OPEN || hdr.msg_type == OCW_MSG_PDM_HS ||
            hdr.msg_type == OCW_MSG_PDM_SEND || hdr.msg_type == OCW_MSG_PDM_END) {
            int rc = ocd_nl_frame_pdm_open(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if ((hdr.msg_type == OCW_MSG_CALL_START || hdr.msg_type == OCW_MSG_CALL_JOIN ||
             hdr.msg_type == OCW_MSG_CALL_INVITE || hdr.msg_type == OCW_MSG_CALL_SUBJECT ||
             hdr.msg_type == OCW_MSG_CALL_RECORD ||
             hdr.msg_type == OCW_MSG_CALL_SHARE || hdr.msg_type == OCW_MSG_CALL_KEY ||
             hdr.msg_type == OCW_MSG_CALL_CAMERA || hdr.msg_type == OCW_MSG_CALL_VIDEO_SUB ||
             hdr.msg_type == OCW_MSG_CALL_TRANSCRIBE) &&
            !ocd_nl_win_ok(&c->call_rl, CALL_RATE_MAX, CALL_RATE_MS)) {
            int rc = ocd_nl_frame_call_start(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_START) {
            int rc = ocd_nl_frame_call_start_2(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_JOIN) {
            int rc = ocd_nl_frame_call_join(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_INVITE) {
            int rc = ocd_nl_frame_call_invite(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_SUBJECT) {
            int rc = ocd_nl_frame_call_subject(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_RECORD) {
            int rc = ocd_nl_frame_call_record(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_HISTORY || hdr.msg_type == OCW_MSG_CALL_DETAIL) {
            int rc = ocd_nl_frame_call_history(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_DELETE) {
            int rc = ocd_nl_frame_call_delete(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_LEAVE) {
            int rc = ocd_nl_frame_call_leave(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_DECLINE) {
            int rc = ocd_nl_frame_call_decline(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_END) {
            int rc = ocd_nl_frame_call_end(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_MEDIA) {
            int rc = ocd_nl_frame_call_media(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_CAMERA) {
            int rc = ocd_nl_frame_call_camera(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_SHARE_SUB) {
            int rc = ocd_nl_frame_call_share_sub(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_VIDEO_SUB) {
            int rc = ocd_nl_frame_call_video_sub(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_TRANSCRIBE) {
            int rc = ocd_nl_frame_call_transcribe(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_SHARE) {
            int rc = ocd_nl_frame_call_share(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CALL_KEY) {
            int rc = ocd_nl_frame_call_key(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_AUDIT_QUERY) {
            int rc = ocd_nl_frame_audit_query(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_ALERTS_LIST || hdr.msg_type == OCW_MSG_ALERT_ACK) {
            int rc = ocd_nl_frame_alerts_list(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_USAGE_REQ) {
            int rc = ocd_nl_frame_usage_req(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_STORAGE_STATUS_REQ) {
            int rc = ocd_nl_frame_storage_status_req(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_UPLOAD_BEGIN) {
            int rc = ocd_nl_frame_upload_begin(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_UPLOAD_CHUNK) {
            int rc = ocd_nl_frame_upload_chunk(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_UPLOAD_END) {
            int rc = ocd_nl_frame_upload_end(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_DOWNLOAD_BEGIN) {
            int rc = ocd_nl_frame_download_begin(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_RELEASE_NOTES_GET) {
            int rc = frame_release_notes_get(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_PREVIEW_PAGE) {
            int rc = ocd_nl_frame_preview_page(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_PREVIEW_BEGIN) {
            int rc = ocd_nl_frame_preview_begin(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_STT_BEGIN) {
            int rc = ocd_nl_frame_stt_begin(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_STT_CHUNK) {
            int rc = ocd_nl_frame_stt_chunk(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_STT_END) {
            int rc = ocd_nl_frame_stt_end(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_EXPORT_GET) {
            int rc = ocd_nl_frame_export_get(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_AUDIO_GET) {
            int rc = ocd_nl_frame_audio_get(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_VOICE_PREVIEW_GET) {
            int rc = ocd_nl_frame_voice_preview_get(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
        if (hdr.msg_type == OCW_MSG_SYNC && ocd_config_get()->dev.test_hooks) {
            int rc = ocd_nl_frame_harness_sync(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        if (hdr.msg_type == OCW_MSG_CLOCK_ADVANCE && ocd_config_get()->dev.test_hooks) {
            int rc = ocd_nl_frame_clock_advance_harness(ep, conns, c, dbw, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
#endif
        if (hdr.msg_type == OCW_MSG_TRANSFER_CANCEL) {
            int rc = ocd_nl_frame_transfer_cancel(ep, conns, c, dbw, frame, flen, hdr, p);
            if (rc == FRAME_NEXT) continue;
            return rc;
        }
        /* No branch claimed this type. Silently ignoring it was indistinguishable
         * from handling it and choosing to say nothing, which is the worst thing
         * to do to an implementer: their frame vanishes and the connection stays
         * up. Every type our own client sends is dispatched above, so reaching
         * here means the peer sent something this version does not define. */
        {
            uint8_t ebuf[128]; ocw_wbuf ew; ocw_wbuf_init(&ew, ebuf, sizeof ebuf);
            ocw_error err = { OCW_ERR_UNEXPECTED_MSG_TYPE, 1, ocw_slice_str("frame"),
                             ocw_slice_str("message type not valid in this state") };
            ocw_encode_error(&ew, c->version, &err);
            ocd_nl_out_append(c, ebuf, ew.len);
            return -1;
        }
    }
}

/* `dbw` because a result can beget a job: read-aloud writes back the voice it
 * chose and marks a served rendering used (ARCH-111).
 *
 * A result about a live encrypted DM goes to its two devices only. */
void ocd_nl_deliver_result(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    ocd_nl_fan_only = r->channel_id ? ocd_nl_pdm_find(r->channel_id) : NULL;
    deliver_result_to(ep, conns, dbw, r);
    ocd_nl_fan_only = NULL;
}

static void deliver_result_to(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    /* An MCP request's steps come back here; a post's answer then goes on to
     * its fan-out below, the HTTP connection already answered and closed. */
    if (r->conn_id && ocd_nl_mcp_result(ep, conns, dbw, r)) return;
    if (r->conn_id && ocd_nl_webapi_result(ep, conns, dbw, r)) return;
    if (r->conn_id && ocd_nl_oa_result(ep, conns, dbw, r)) return;
    if (r->type == OCD_RES_SCIM) { ocd_nl_result_scim(ep, conns, dbw, r); return; }
    if (r->conn_id && ocd_nl_widget_result(ep, conns, dbw, r)) return;
    ocd_nl_widget_after(ep, conns, dbw, r);
    /* Somebody joined -- by invitation, a first sign-in, an account made on the
     * pages: everyone connected learns them now, not at their next LIST_USERS.
     * Before the answer, so the newcomer's own first connection, not signed in
     * yet, is not sent a row its own roster request brings anyway. */
    if (r->joined) ocd_nl_send_to_all_authed(ep, conns, ocd_nl_enc, ocd_nl_encode_user_list(r));
    /* ...and whoever invited them is told so, on each of their connections. */
    if (r->joined && r->joined_inviter && r->n_ulist) {
        ocw_wbuf jw;
        ocw_wbuf_init(&jw, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_invitee_joined ij = { r->ulist[0].user_id };
        if (ocw_encode_invitee_joined(&jw, OCW_PROTOCOL_VERSION, &ij) == OCW_OK)
            for (conn *t = ocd_nl_user_head(r->joined_inviter), *next; t; t = next) {
                next = t->u_next;
                ocd_nl_send_bytes(ep, conns, t->fd, ocd_nl_enc, jw.len);
            }
    }
    switch (r->type) {
    case OCD_RES_AUTH_OK:
        ocd_nl_result_auth_ok(ep, conns, dbw, r);
        break;
    case OCD_RES_AUTH_ERR:
        ocd_nl_result_auth_err(ep, conns, dbw, r);
        break;
    case OCD_RES_LOGOUT_OK:
        ocd_nl_result_logout_ok(ep, conns, dbw, r);
        break;
    case OCD_RES_SEND_OK:
        ocd_nl_result_send_ok(ep, conns, dbw, r);
        ocd_nl_search_hits_fanout(ep, conns, r);
        break;
    case OCD_RES_SEARCH_CHANNEL:
        ocd_nl_result_search_channel(ep, conns, dbw, r);
        break;
    case OCD_RES_SEND_ERR:
        ocd_nl_result_send_err(ep, conns, dbw, r);
        break;
    case OCD_RES_DEVICE_TOKEN_OK:
    case OCD_RES_DEVICE_TOKEN_ERR:
        ocd_nl_result_device_token_ok(ep, conns, dbw, r);
        break;
    case OCD_RES_SNIPPET_EDITED:
        ocd_nl_result_snippet_edited(ep, conns, dbw, r);
        break;
    case OCD_RES_EDIT_OK:
        ocd_nl_result_edit_ok(ep, conns, dbw, r);
        break;
    case OCD_RES_DELETE_OK:
        ocd_nl_result_delete_ok(ep, conns, dbw, r);
        break;
    case OCD_RES_RESTORE_OK:
        ocd_nl_result_restore_ok(ep, conns, dbw, r);
        break;
    case OCD_RES_MESSAGE_MOVED:
        ocd_nl_result_message_moved(ep, conns, dbw, r);
        break;
    case OCD_RES_MOVE_ERR:
        ocd_nl_result_move_err(ep, conns, dbw, r);
        break;
    case OCD_RES_EDIT_ERR:
    case OCD_RES_RESTORE_ERR:
    case OCD_RES_DELETE_ERR:
        ocd_nl_result_edit_err(ep, conns, dbw, r);
        break;
    case OCD_RES_CHANNEL_INFO:
        ocd_nl_result_channel_info(ep, conns, dbw, r);
        /* A DM opened again by someone who had closed it: their other devices too. */
        if (r->conv_reopened) ocd_nl_send_conv_closed(ep, conns, r->user_id, r->channel_id, 0, r->conn_id);
        break;
    case OCD_RES_CONV_CLOSED:
        ocd_nl_result_conv_closed(ep, conns, dbw, r);
        break;
    case OCD_RES_CHANNEL_ERR:
        ocd_nl_result_channel_err(ep, conns, dbw, r);
        break;
    case OCD_RES_CHANNEL_LIST:
        ocd_nl_result_channel_list(ep, conns, dbw, r);
        break;
    case OCD_RES_USER_LIST:
        ocd_nl_result_user_list(ep, conns, dbw, r);
        break;
    case OCD_RES_INVITE_OK:
        ocd_nl_result_invite_ok(ep, conns, dbw, r);
        break;
    case OCD_RES_CREDENTIAL_RESET:
        ocd_nl_result_credential_reset(ep, conns, dbw, r);
        break;
    case OCD_RES_INVITE_ERR:
    case OCD_RES_SETROLE_ERR:
    case OCD_RES_USER_ERR:
        ocd_nl_result_invite_err(ep, conns, dbw, r);
        break;
    case OCD_RES_SETROLE_OK:
        ocd_nl_result_setrole_ok(ep, conns, dbw, r);
        break;
    case OCD_RES_USER_UPDATED:
        ocd_nl_result_user_updated(ep, conns, dbw, r);
        break;
    case OCD_RES_REACTION_OK:
        ocd_nl_result_reaction_ok(ep, conns, dbw, r);
        break;
    case OCD_RES_REACTION_ERR:
        ocd_nl_result_reaction_err(ep, conns, dbw, r);
        break;
    case OCD_RES_REACTIONS:
        ocd_nl_result_reactions(ep, conns, dbw, r);
        break;
    case OCD_RES_POLL:
        ocd_nl_result_poll(ep, conns, dbw, r);
        break;
    case OCD_RES_POLL_EDITED:
        /* The author changed it: the new definition to the conversation, each
         * member keeping the selection they had (REQ-225). */
        ocd_nl_fanout_polls(ep, conns, r);
        break;
    case OCD_RES_TODO:
        /* A list changed: its whole state to the conversation. */
        ocd_nl_fanout_todos(ep, conns, r);
        break;
    case OCD_RES_TODO_ERR:
        ocd_nl_result_todo_err(ep, conns, dbw, r);
        break;
    case OCD_RES_POLL_VOTERS:
        ocd_nl_result_poll_voters(ep, conns, dbw, r);
        break;
    case OCD_RES_POLL_ERR:
        ocd_nl_result_poll_err(ep, conns, dbw, r);
        break;
    case OCD_RES_PIN_OK:
        ocd_nl_result_pin_ok(ep, conns, dbw, r);
        break;
    case OCD_RES_PIN_ERR:
        ocd_nl_result_pin_err(ep, conns, dbw, r);
        break;
    case OCD_RES_PINS:
        ocd_nl_result_pins(ep, conns, dbw, r);
        break;
    case OCD_RES_MEDIA_OK:
        ocd_nl_result_media_ok(ep, conns, dbw, r);
        break;
    case OCD_RES_MEDIA_ERR:
        ocd_nl_result_media_err(ep, conns, dbw, r);
        break;
    case OCD_RES_SAVED_OK:
        ocd_nl_result_saved_ok(ep, conns, dbw, r);
        break;
    case OCD_RES_REMINDER_DUE:
        ocd_nl_result_reminder_due(ep, conns, dbw, r);
        break;
    case OCD_RES_RECAP:
        ocd_nl_result_recap(ep, conns, dbw, r);
        break;
    case OCD_RES_RECAP_QUEUED:
        ocd_nl_result_recap_queued(ep, conns, dbw, r);
        break;
    case OCD_RES_COLLAPSED:
        ocd_nl_result_collapsed(ep, conns, dbw, r);
        break;
    case OCD_RES_TODO_ITEM:
        ocd_nl_result_todo_item(ep, conns, dbw, r);
        break;
    case OCD_RES_SAVED_LIST:
        ocd_nl_result_saved_list(ep, conns, dbw, r);
        break;
    case OCD_RES_ACTIVITY:
        ocd_nl_result_activity(ep, conns, dbw, r);
        break;
    case OCD_RES_MEMBER_LIST:
        ocd_nl_result_member_list(ep, conns, dbw, r);
        break;
    case OCD_RES_FILE_LIST:
        ocd_nl_result_file_list(ep, conns, dbw, r);
        break;
    case OCD_RES_FILE_FOLDERS:
    case OCD_RES_FOLDER_ERR:
        ocd_nl_result_file_folders(ep, conns, dbw, r);
        break;
    case OCD_RES_CHANNEL_FEEDS:
    case OCD_RES_FEED_ERR:
    case OCD_RES_FEEDS_DUE:
        ocd_nl_result_channel_feeds(ep, conns, dbw, r);
        break;
    case OCD_RES_FILE_ACCESS:
    case OCD_RES_FILE_ACCESS_ERR:
        ocd_nl_result_file_access(ep, conns, dbw, r);
        break;
    case OCD_RES_CHANNEL_DESCRIPTION:
        ocd_nl_result_channel_description(ep, conns, dbw, r);
        break;
    case OCD_RES_FOUND_AT_TIME:
        ocd_nl_result_found_at_time(ep, conns, dbw, r);
        break;
    case OCD_RES_LIST_ERR:
        result_list_err(ep, conns, dbw, r);
        break;
    case OCD_RES_REPLY_OK:
        result_reply_ok(ep, conns, dbw, r);
        ocd_nl_search_hits_fanout(ep, conns, r);
        break;
    case OCD_RES_REPLY_ERR:
        result_reply_err(ep, conns, dbw, r);
        break;
    case OCD_RES_THREAD:
        ocd_nl_result_thread(ep, conns, dbw, r);
        break;
    case OCD_RES_SEARCH:
        ocd_nl_result_search(ep, conns, dbw, r);
        break;
    case OCD_RES_TYPING:
        ocd_nl_result_typing(ep, conns, dbw, r);
        break;
    case OCD_RES_ATTACH_CREATED:
        ocd_nl_result_attach_created(ep, conns, dbw, r);
        break;
    case OCD_RES_ATTACH_OK:
        ocd_nl_result_attach_ok(ep, conns, dbw, r);
        break;
    case OCD_RES_PREVIEW_STORED:
        /* The attachment went while its previews were made: their bytes go too. */
        for (int i = 0; i < 2; i++) {
            if (!r->pv_drop[i]) continue;
            ocd_xfer_job *dj = ocd_xfer_job_new(OCD_XFER_DELETE, 0);
            if (dj && (dj->key = strdup(r->pv_drop[i]))) ocd_xferpool_submit(ocd_nl_xfers, dj);
            else ocd_xfer_job_free(dj);
        }
        break;
    case OCD_RES_PREVIEW_META:
        ocd_nl_result_preview_meta(ep, conns, dbw, r);
        break;
    case OCD_RES_PREVIEW_ERR:
        ocd_nl_result_preview_err(ep, conns, dbw, r);
        break;
    case OCD_RES_STT_PREP:
        ocd_nl_result_stt_prep(ep, conns, dbw, r);
        break;
    case OCD_RES_TTS_META:
        ocd_nl_result_tts_meta(ep, conns, dbw, r);
        break;
    case OCD_RES_TTS_STORED:
        ocd_nl_result_tts_stored(ep, conns, dbw, r);
        break;
    case OCD_RES_TTS_ERR:
        ocd_nl_result_tts_err(ep, conns, dbw, r);
        break;
    case OCD_RES_EXPORT_META:
        ocd_nl_result_export_meta(ep, conns, dbw, r);
        break;
    case OCD_RES_EXPORT_ERR:
        ocd_nl_result_export_err(ep, conns, dbw, r);
        break;
    case OCD_RES_ATTACH_META:
        ocd_nl_result_attach_meta(ep, conns, dbw, r);
        break;
    case OCD_RES_SUMMARY:
        ocd_nl_result_summary(ep, conns, dbw, r);
        break;
    case OCD_RES_SUMMARY_NEED:
        ocd_nl_result_summary_need(ep, conns, dbw, r);
        break;
    case OCD_RES_SUMMARY_QUEUE:
        ocd_nl_result_summary_queue(ep, conns, dbw, r);
        break;
    case OCD_RES_SUMMARY_FAILALL:
        /* Summaries did not come up: each request that waited is told so. */
        for (size_t i = 0; i < r->n_sum_places; i++) {
            conn *c = ocd_nl_find_by_id(conns, r->sum_places[i].conn_id);
            if (c)
                ocd_nl_send_summary(ep, conns, c, r->sum_places[i].req_id, OCW_SUM_UNAVAILABLE, 0, 0, 0, 0, "",
                             "Summaries could not be started on this server.");
        }
        break;
    case OCD_RES_STORAGE_STATUS:
        ocd_nl_result_storage_status(ep, conns, dbw, r);
        break;
    case OCD_RES_AUDIT_PAGE:
        ocd_nl_result_audit_page(ep, conns, dbw, r);
        break;
    case OCD_RES_AUDIT_ERR:
        ocd_nl_result_audit_err(ep, conns, dbw, r);
        break;
    case OCD_RES_ALERTS_SUMMARY:
        ocd_nl_result_alerts_summary(ep, conns, dbw, r);
        break;
    case OCD_RES_ALERTS:
        ocd_nl_result_alerts(ep, conns, dbw, r);
        break;
    case OCD_RES_ALERTS_ERR:
        ocd_nl_result_alerts_err(ep, conns, dbw, r);
        break;
    case OCD_RES_USAGE:
        ocd_nl_result_usage(ep, conns, dbw, r);
        break;
    case OCD_RES_USAGE_ERR:
        ocd_nl_result_usage_err(ep, conns, dbw, r);
        break;
    case OCD_RES_STORAGE_ERR:
        ocd_nl_result_storage_err(ep, conns, dbw, r);
        break;
    case OCD_RES_STORAGE_MAINT:
        ocd_nl_result_storage_maint(ep, conns, dbw, r);
        break;
    case OCD_RES_ATTACH_ERR:
        ocd_nl_result_attach_err(ep, conns, dbw, r);
        break;
    case OCD_RES_OUTWH_CHECK:
        ocd_nl_result_outwh_check(ep, conns, dbw, r);
        break;
    case OCD_RES_OUTWH_SECRET:
        ocd_nl_result_outwh_secret(ep, conns, dbw, r);
        break;
    case OCD_RES_MESSAGE_VERSIONS:
    case OCD_RES_MESSAGE_VERSIONS_ERR:
        ocd_nl_result_message_versions(ep, conns, dbw, r);
        break;
    case OCD_RES_REMINDERS:
    case OCD_RES_REMINDER_ERR:
        ocd_nl_result_reminders(ep, conns, dbw, r);
        break;
    case OCD_RES_DELETED_FILES:
    case OCD_RES_RESTORE_FILE_ERR:
        ocd_nl_result_deleted_files(ep, conns, dbw, r);
        break;
    case OCD_RES_OUTWH_LIST:
        ocd_nl_result_outwh_list(ep, conns, dbw, r);
        break;
    case OCD_RES_OUTWH_ERR:
        ocd_nl_result_outwh_err(ep, conns, dbw, r);
        break;
    case OCD_RES_OUTWH_DUE:
        ocd_nl_result_outwh_due(ep, conns, dbw, r);
        break;
    case OCD_RES_APP_SOCK_DUE:
        ocd_nl_result_app_sock_due(ep, conns, dbw, r);
        break;
    case OCD_RES_APP_COMMANDS:
        ocd_nl_result_app_commands(ep, conns, r);
        break;
    case OCD_RES_APP_RUN:
        ocd_nl_result_app_run(ep, conns, dbw, r);
        break;
    case OCD_RES_APP_OPTIONS:
        ocd_nl_app_options_send(ep, conns, r->conn_id, (uint32_t)r->app_response_id, r->app_json, r->app_err);
        break;
    case OCD_RES_APP_RESPOND:
        ocd_nl_result_app_respond(ep, conns, dbw, r);
        break;
    case OCD_RES_APP_SVC:
        ocd_nl_result_app_svc(ep, conns, dbw, r);
        break;
    case OCD_RES_APP_VIEW:
        ocd_nl_result_app_view(ep, conns, r);
        break;
    case OCD_RES_ALT_TEXT:
        ocd_nl_result_alt_text(ep, conns, dbw, r);
        break;
    case OCD_RES_ALT_TEXT_ERR:
        ocd_nl_result_alt_text_err(ep, conns, dbw, r);
        break;
    case OCD_RES_MAIL_ADDRESS:
        ocd_nl_result_mail_address(ep, conns, dbw, r);
        break;
    case OCD_RES_MAIL_POSTED:
    case OCD_RES_MAIL_REFUSED:
        ocd_nl_result_mail_posted(ep, conns, dbw, r);
        break;
    case OCD_RES_EMAIL_PREFS:
        ocd_nl_result_email_prefs(ep, conns, dbw, r);
        break;
    case OCD_RES_EMAIL_OWED:
        if (r->email_owed) ocd_nl_email_wake();
        break;
    case OCD_RES_SIDEBAR_SUGGESTIONS:
        ocd_nl_result_sidebar_suggestions(ep, conns, dbw, r);
        break;
    case OCD_RES_BOOKMARKS:
        ocd_nl_result_bookmarks(ep, conns, dbw, r);
        break;
    case OCD_RES_BOOKMARK_ERR:
        ocd_nl_result_bookmark_err(ep, conns, dbw, r);
        break;
    case OCD_RES_DMCONV:
        ocd_nl_result_dmconv(ep, conns, dbw, r);
        break;
    case OCD_RES_OUTWH_DONE:
        break;   /* a webhook turned off has told its owners and admins already */
    case OCD_RES_AGENT_TOKEN:
        ocd_nl_result_agent_token(ep, conns, dbw, r);
        break;
    case OCD_RES_TOKEN_LIST:
        ocd_nl_result_token_list(ep, conns, dbw, r);
        break;
    case OCD_RES_AGENT_ERR:
        ocd_nl_result_agent_err(ep, conns, dbw, r);
        break;
    case OCD_RES_APPS:
    case OCD_RES_APP_DELEGATES:
    case OCD_RES_APP_ERR:
    case OCD_RES_APP_CODE:
    case OCD_RES_APP_HOOK:
    case OCD_RES_APP_LINKS:
    case OCD_RES_APP_GRANTS:
        ocd_nl_result_apps(ep, conns, dbw, r);
        if (r->type == OCD_RES_APPS) ocd_nl_apprt_refresh(dbw);   /* an install, a switch, a package: the runtime's list again */
        break;
    case OCD_RES_EPHEMERAL:
        ocd_nl_result_ephemeral(ep, conns, r);
        break;
    case OCD_RES_OAUTH_APPROVAL:
        ocd_nl_result_oauth_approval(ep, conns, dbw, r);
        break;
    case OCD_RES_OAUTH_DECIDED:
        ocd_nl_result_oauth_decided(ep, conns, dbw, r);
        break;
    case OCD_RES_OAUTH_LIST:
        ocd_nl_result_oauth_list(ep, conns, dbw, r);
        break;
    case OCD_RES_OAUTH_ERR:
        ocd_nl_result_oauth_err(ep, conns, dbw, r);
        break;
    case OCD_RES_WEBHOOK_CREATED:
        ocd_nl_result_webhook_created(ep, conns, dbw, r);
        break;
    case OCD_RES_WEBHOOK_POSTED:
        ocd_nl_result_webhook_posted(ep, conns, dbw, r);
        break;
    case OCD_RES_WEB_OK:
    case OCD_RES_WEB_ERR:
    case OCD_RES_WEB_STEP2:
    case OCD_RES_WEB_SECURITY:
        ocd_nl_web_result(ep, conns, r);
        break;
    case OCD_RES_WEBHOOK_ERR:
        ocd_nl_result_webhook_err(ep, conns, dbw, r);
        break;
    case OCD_RES_GROUP_LIST:
        ocd_nl_result_group_list(ep, conns, dbw, r);
        break;
    case OCD_RES_GROUP_CHANGED:
    case OCD_RES_GROUP_DELETED:
        ocd_nl_result_group_changed(ep, conns, dbw, r);
        break;
    case OCD_RES_GROUP_ERR:
        ocd_nl_result_group_err(ep, conns, dbw, r);
        break;
    case OCD_RES_LINKIFIERS:
    case OCD_RES_LINKIFIER_ERR:
        ocd_nl_result_linkifiers(ep, conns, dbw, r);
        break;
    case OCD_RES_PROFILE_FIELDS:
        ocd_nl_result_profile_fields(ep, conns, dbw, r);
        break;
    case OCD_RES_EMOJI_LIST:
        ocd_nl_result_emoji_list(ep, conns, dbw, r);
        break;
    case OCD_RES_SESSION_LIST:
        ocd_nl_result_session_list(ep, conns, dbw, r);
        break;
    case OCD_RES_FILE_CHANNELS:
        ocd_nl_result_file_channels(ep, conns, dbw, r);
        break;
    case OCD_RES_PROFILE_INFO:
        ocd_nl_result_profile_info(ep, conns, dbw, r);
        break;
    case OCD_RES_INVITE_LIST:
        ocd_nl_result_invite_list(ep, conns, dbw, r);
        break;
    case OCD_RES_INVITE_REVOKED:
        ocd_nl_result_invite_revoked(ep, conns, dbw, r);
        break;
    case OCD_RES_WEBHOOK_LIST:
        ocd_nl_result_webhook_list(ep, conns, dbw, r);
        break;
    case OCD_RES_WEBHOOK_DELETED:
        ocd_nl_result_webhook_deleted(ep, conns, dbw, r);
        break;
    case OCD_RES_NOTIFY_PREFS:
        ocd_nl_result_notify_prefs(ep, conns, dbw, r);
        break;
    case OCD_RES_THREAD_LIST:
        ocd_nl_result_thread_list(ep, conns, dbw, r);
        break;
    case OCD_RES_THREAD_ONE:
        ocd_nl_result_thread_one(ep, conns, dbw, r);
        break;
    case OCD_RES_SCHEDULE:
        ocd_nl_result_schedule(ep, conns, dbw, r);
        break;
    case OCD_RES_MUTED_USERS:
        ocd_nl_result_muted_users(ep, conns, dbw, r);
        break;
    case OCD_RES_SEARCH_EXCLUDED:
        ocd_nl_result_search_excluded(ep, conns, dbw, r);
        break;
    case OCD_RES_BLOCKS:
        ocd_nl_result_blocks(ep, conns, dbw, r);
        break;
    case OCD_RES_BLOCK_LIST:
        ocd_nl_result_block_list(ep, conns, dbw, r);
        break;
    case OCD_RES_BLOCK_LIST_ERR:
        ocd_nl_result_block_list_err(ep, conns, dbw, r);
        break;
    case OCD_RES_ALERT_PREFS:
        ocd_nl_result_alert_prefs(ep, conns, dbw, r);
        break;
    case OCD_RES_SNOOZE:
        ocd_nl_result_snooze(ep, conns, dbw, r);
        break;
    case OCD_RES_NOTIFY_ERR:
        ocd_nl_result_notify_err(ep, conns, dbw, r);
        break;
    case OCD_RES_SCHEDULED:
        ocd_nl_result_scheduled(ep, conns, dbw, r);
        break;
    case OCD_RES_SCHEDULED_LIST:
        ocd_nl_result_scheduled_list(ep, conns, dbw, r);
        break;
    case OCD_RES_SCHED_FIRED:
        /* Nothing was due, or the one that was could not be delivered and has
         * been marked for its author. A delivered one comes back as SEND_OK and
         * is broadcast by that case, which is the point of ARCH-102. One that
         * failed names its id: the sweep goes on at once to whatever was due
         * behind it, as it does after a delivery. */
        if (r->sched.id) ocd_nl_sched_more = 1;
        break;
    case OCD_RES_DRAFT:
        ocd_nl_result_draft(ep, conns, dbw, r);
        break;
    case OCD_RES_DRAFTS:
        ocd_nl_result_drafts(ep, conns, dbw, r);
        break;
    case OCD_RES_CLIENT_SETTINGS:
        ocd_nl_result_client_settings(ep, conns, dbw, r);
        break;
    case OCD_RES_PROFILE_UPDATED:
        ocd_nl_result_profile_updated(ep, conns, dbw, r);
        break;
    case OCD_RES_PROFILE_ERR:
        ocd_nl_result_profile_err(ep, conns, dbw, r);
        break;
    case OCD_RES_READ_CURSOR:
        ocd_nl_result_read_cursor(ep, conns, dbw, r);
        break;
    case OCD_RES_READ_RECEIPTS:
        ocd_nl_result_read_receipts(ep, conns, dbw, r);
        break;
    case OCD_RES_OWN_READ_CURSOR:
        ocd_nl_result_own_read_cursor(ep, conns, dbw, r);
        break;
    case OCD_RES_CALL_AUTH:
        ocd_nl_result_call_auth(ep, conns, dbw, r);
        break;
    case OCD_RES_CALL_STARTED:
        ocd_nl_result_call_started(ep, conns, dbw, r);
        break;
    case OCD_RES_CALL_ERR:
        ocd_nl_result_call_err(ep, conns, dbw, r);
        break;
    case OCD_RES_RECORDING_STARTED:
        ocd_nl_result_recording_started(ep, conns, dbw, r);
        break;
    case OCD_RES_REC_PEOPLE:
        ocd_nl_result_rec_people(ep, conns, dbw, r);
        break;
    case OCD_RES_RECORDINGS_PENDING:
        ocd_nl_result_recordings_pending(ep, conns, dbw, r);
        break;
    case OCD_RES_RECORDING_DONE:
    case OCD_RES_TRANSCRIPT_POSTED:
        ocd_nl_result_recording_done(ep, conns, dbw, r);
        break;
    case OCD_RES_TRANSCRIPT_LINES:
        ocd_nl_result_transcript_lines(ep, conns, dbw, r);
        break;
    case OCD_RES_CALL_FRAME:
        ocd_nl_result_call_frame(ep, conns, dbw, r);
        break;
    case OCD_RES_CALL_DELETED:
        ocd_nl_result_call_deleted(ep, conns, dbw, r);
        break;
    case OCD_RES_CALL_EVENT:
        ocd_nl_result_call_event(ep, conns, dbw, r);
        break;
    case OCD_RES_NOTICE:
        ocd_nl_result_notice(ep, conns, dbw, r);
        break;
    case OCD_RES_UNFURL_STORED:
        ocd_nl_result_unfurl_stored(ep, conns, dbw, r);
        break;
    default: break;
    }
}

/* The sweep's interval, from the configuration (config.c: fifteen seconds). */
__thread uint64_t ocd_nl_sched_tick_ms;   /* from the configuration, when the loop starts */

/* The cache in front of S3, in the journal: on every pass while anything is
 * waiting for the store or the store is failing, and hourly otherwise. Nobody
 * has to act on it -- the uploader retries by itself -- but it is how anyone
 * looking can see that attachments are, or are not yet, off the box. */
static void log_blob_cache(uint64_t now) {
    static uint64_t last_ms;
    ocd_blob_cache_stats cs;
    if (ocd_blobstore_cache_stats(ocd_nl_blobs, &cs) != 0) return;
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

/* Run the storage maintenance pass if its interval has elapsed (ARCH-78).
 *
 * Driven by the net loop's regular tick rather than by incoming writes: an idle
 * tenant is exactly the one whose disk fills with nothing prompting a cleanup,
 * so piggybacking on traffic (the way ARCH-44's idempotency prune does) would
 * stop precisely when it matters most. The pass itself is a DB job — finding
 * what to reclaim is a query — and the bytes are deleted by the transfer pool
 * when the result comes back. */
static void maybe_run_maintenance(ocd_dbwriter *dbw) {
    uint64_t now = ocd_nl_now_ms();
    if (ocd_nl_last_maint_ms && now - ocd_nl_last_maint_ms < ocd_nl_spol.interval_ms) return;
    ocd_nl_last_maint_ms = now;
    ocd_activity_wake_at(OCD_WAKE_MAINTENANCE, now + OCD_ACTIVITY_MAINT_WAKE_MS);

    /* Free space is measured on local disk only: an S3 store's is not ours to
     * sample, and a low local filesystem must not evict from S3 or refuse
     * uploads that would never have used it. Unmeasured, nothing is under
     * pressure and nothing is refused (storage.c); the sweeps below still run. */
    if (ocd_blobstore_is_local(ocd_nl_blobs)) ocd_storage_sample(ocd_nl_blob_dir, now, &ocd_nl_sstat);
    else log_blob_cache(now);

    /* Eviction is the destructive tier, so it is requested only when free space
     * is genuinely below the watermark AND the operator left it enabled. The
     * orphan sweep runs every pass regardless: it frees bytes nobody was ever
     * promised, so there is no reason to wait for pressure. */
    int pressure = ocd_storage_under_pressure(&ocd_nl_sstat, &ocd_nl_spol);

    ocd_job *j = ocd_job_new(OCD_JOB_STORAGE_MAINT, 0);   /* no connection owns this */
    if (!j) return;
    j->maint_max_age_ms = ocd_nl_spol.max_age_ms;
    j->maint_grace_ms   = ocd_nl_spol.grace_ms;
    j->maint_batch      = ocd_nl_spol.batch;
    j->maint_evict      = (pressure && ocd_nl_spol.evict_enabled);
    j->audit_max_age_ms = ocd_nl_spol.audit_max_age_ms;
    j->maint_widget_days = ocd_config_get()->widget.enabled ? (uint32_t)ocd_config_get()->widget.idle_days : 0;   /* WEB-WIDGET.md §3 */
    j->maint_rec_days   = (uint32_t)ocd_config_get()->call_recording.days;   /* CALLS.md §8 */
    j->maint_retention_days = (uint32_t)ocd_config_get()->retention_days;   /* REQ-250 */
    ocd_dbwriter_submit(dbw, j);
}

uint64_t ocd_netloop_refused_networks(void) { return __atomic_load_n(&ocd_nl_net_refused, __ATOMIC_RELAXED); }

/* Take every connection waiting on a listener and hand each to the I/O threads:
 * the TLS port's, or the plaintext health port's (`plain`, ARCH-25). Both are
 * counted against their source under the same per-address cap; only the TLS
 * port's are held to the allowed networks. */
static void accept_all(int lfd, int plain, conn **conns, const ocd_trusted_proxies *trusted,
                       const ocd_trusted_proxies *allowed, int max_per_ip, uint32_t send_rate_max) {
    for (;;) {
        struct sockaddr_storage ss;
        socklen_t sl = sizeof ss;
        int cfd = accept(lfd, (struct sockaddr *)&ss, &sl);
        if (cfd < 0) break;
        if (cfd >= NETLOOP_MAX_FD || set_nonblock(cfd) < 0) { close(cfd); continue; }
        /* Peer IP (for the accept throttle + per-source auth limit). */
        char src[46] = {0};
        ocd_listen_peer_text(&ss, src, sizeof src);
        /* A trusted forwarder speaks for somebody else, and says who in a
         * header: the cap is applied once that is read, to the client
         * it names rather than to the forwarder. The health port reads no
         * header: an orchestrator probes it directly. */
        int via_proxy = !plain && ocd_trusted_proxies_match(trusted, &ss);
        /* A direct client outside the allowed networks is closed here, before
         * anything is spent on it; a proxied one once its header is read. */
        if (!plain && !via_proxy && !ocd_nl_network_allowed(allowed, &ss)) {
            ocd_nl_network_refused(src);
            close(cfd);
            continue;
        }
        /* Throttle a single IP before spending a conn/TLS context on it. */
        if (!via_proxy && max_per_ip > 0 && ocd_nl_conns_from_ip(conns, src) >= max_per_ip) {
            close(cfd);
            continue;
        }
        conn *c = calloc(1, sizeof *c);
        if (!c) { close(cfd); continue; }
        c->fd = cfd;
        memcpy(c->source, src, sizeof c->source);
        c->send_rate_max = send_rate_max;
        c->conn_id = ocd_nl_next_conn_id++;
        c->accepted_ms = ocd_nl_now_ms();
        c->state = CONN_OPENING;
        if (ocd_nl_index_add(c) != 0) { free(c); close(cfd); continue; }
        int rc = plain ? ocd_ioloop_adopt_plain(g_io, cfd, c->conn_id, src)
                       : ocd_ioloop_adopt(g_io, cfd, c->conn_id, src, via_proxy);
        if (rc != 0) {
            index_remove(c); free(c); close(cfd);
            continue;
        }
        conns[cfd] = c;
    }
}

void ocd_nl_loop_state_free(conn **conns) {
    free(conns);
    free(ocd_nl_enc); ocd_nl_enc = NULL;
    free(ocd_nl_enc_participant); ocd_nl_enc_participant = NULL;
    /* A call still open when the loop stops: its invitees go with it. */
    for (int i = 0; ocd_nl_calls && i < MAX_CALLS; i++) {
        free(ocd_nl_calls[i].invitees);
        for (size_t k = 0; k < ocd_nl_calls[i].tr_n; k++) free(ocd_nl_calls[i].tr_lines[k].text);
        free(ocd_nl_calls[i].tr_lines);
    }
    free(ocd_nl_calls); ocd_nl_calls = NULL;
    if (ocd_nl_pdms) { for (int i = 0; i < PDM_MAX; i++) if (ocd_nl_pdms[i].id) ocd_nl_pdm_free(&ocd_nl_pdms[i]); }
    free(ocd_nl_pdms); ocd_nl_pdms = NULL;
}

/* The port `fd` is bound to, or 0. */
static int bound_port(int fd) {
    struct sockaddr_storage ss;
    socklen_t sl = sizeof ss;
    if (getsockname(fd, (struct sockaddr *)&ss, &sl) != 0) return 0;
    if (ss.ss_family == AF_INET6) return ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
    if (ss.ss_family == AF_INET) return ntohs(((struct sockaddr_in *)&ss)->sin_port);
    return 0;
}

/* The timed sweeps every turn of the loop makes, whatever arrived: storage
 * maintenance, scheduled sends and reminders, lapsed pauses, private DMs and
 * Recorders, outgoing webhooks, release notes, a failed summary model, the
 * connections that never signed in, sessions in use, deferred presence, and --
 * at most every half second, by `*last_sweep` -- the relay's silent participants
 * and the call seats nobody came back to. Each keeps its own interval on the
 * loop's clock. */
/* In development mode, while anyone is in a call, the relay's traffic so far,
 * every OCD_RELAY_TRAFFIC_LOG_MS: what a benchmark reads the relay's load from
 * (tools/manual/call_bench.sh). */
#define OCD_RELAY_TRAFFIC_LOG_MS 5000
static uint64_t g_relay_logged_ms;
static void relay_traffic_log(uint64_t now) {
    if (ocd_config_get()->mode != OCD_MODE_DEVELOPMENT || !ocd_relay_count(ocd_nl_relay)) return;
    if (g_relay_logged_ms && now - g_relay_logged_ms < OCD_RELAY_TRAFFIC_LOG_MS) return;
    g_relay_logged_ms = now;
    ocd_relay_traffic tr;
    ocd_relay_traffic_of(ocd_nl_relay, &tr);
    fprintf(stderr, "openchimed: relay traffic at %llu ms: in %llu datagrams %llu bytes, out %llu datagrams %llu bytes, %zu in calls\n",
            (unsigned long long)now, (unsigned long long)tr.in_datagrams, (unsigned long long)tr.in_bytes,
            (unsigned long long)tr.out_datagrams, (unsigned long long)tr.out_bytes, ocd_relay_count(ocd_nl_relay));
}

void ocd_nl_loop_sweeps(int ep, conn **conns, ocd_dbwriter *dbw, uint64_t *last_sweep) {
    maybe_run_maintenance(dbw);
    ocd_nl_maybe_fire_scheduled(dbw);
    ocd_nl_expire_snoozes(ep, conns);
    ocd_nl_pdm_expire(ep, conns);
    ocd_nl_call_recorders_tick();
    ocd_nl_widget_tick(ep, conns);
    ocd_nl_owh_tick(ep, conns, dbw);
    ocd_nl_apprt_tick(ep, conns, dbw);
    ocd_nl_appsock_tick(ep, conns, dbw);
    ocd_nl_feeds_tick(dbw);
    ocd_nl_deliver_release_notes(ep, conns);
    if (__atomic_exchange_n(&ocd_nl_sum_failed_pending, 0, __ATOMIC_ACQ_REL)) {
        ocd_job *j = ocd_job_new(OCD_JOB_SUMMARY_FAIL, 0);
        if (j) ocd_dbwriter_submit(dbw, j);
    }
    ocd_nl_close_unauthed(ep, conns);
    ocd_nl_sessions_seen(conns, dbw);
    ocd_nl_flush_deferred_presence(ep, conns);
    if (ocd_nl_relay) {
        uint64_t sm = __atomic_load_n(&ocd_nl_relay_silence_ms, __ATOMIC_RELAXED);
        ocd_relay_set_silence_ms(ocd_nl_relay, sm);
        uint64_t t = ocd_nl_now_ms();
        if (t - *last_sweep >= 500) {
            *last_sweep = t;
            ocd_relay_sweep(ocd_nl_relay);
            ocd_nl_call_expire_detached(ep, conns);
            relay_traffic_log(t);
        }
    }
}

int ocd_netloop_run(int port, ocn_tls_server *tls, ocd_dbwriter *dbw,
                   volatile sig_atomic_t *stop) {
    return ocd_netloop_run_ex(port, tls, dbw, stop, NULL);
}

int ocd_netloop_run_ex(int port, ocn_tls_server *tls, ocd_dbwriter *dbw,
                      volatile sig_atomic_t *stop, ocd_netloop_view *view) {
    g_view = view;
    int rc = netloop_serve(port, tls, dbw, stop);
    g_view = NULL;
    if (view) __atomic_store_n(&view->ended, 1, __ATOMIC_RELEASE);
    return rc;
}

static int netloop_serve(int port, ocn_tls_server *tls, ocd_dbwriter *dbw,
                         volatile sig_atomic_t *stop) {
    conn **conns = calloc(NETLOOP_MAX_FD, sizeof *conns);
    /* The loop's own state (ARCH-22): a process may run more than one loop --
     * the test suites do -- and each has its own calls, encoders and timers. */
    ocd_nl_enc = malloc(OCW_MAX_FRAME_SIZE);
    ocd_nl_enc_participant = malloc(OCW_MAX_FRAME_SIZE);
    ocd_nl_calls = calloc(MAX_CALLS, sizeof *ocd_nl_calls);
    ocd_nl_pdms = calloc(PDM_MAX, sizeof *ocd_nl_pdms);
    ocd_nl_sched_tick_ms = ocd_config_get()->sched_tick_ms;
    ocd_nl_last_sched_ms = 0; ocd_nl_sched_more = 0; ocd_nl_next_conn_id = 1;
    ocd_nl_last_maint_ms = 0; ocd_nl_dnd_dirty = 0;
    ocd_nl_tts_waits = NULL;
    ocd_nl_stt_pend = NULL;
    if (!conns || !ocd_nl_enc || !ocd_nl_enc_participant || !ocd_nl_calls || !ocd_nl_pdms) {
        NETLOOP_FAIL("allocating the connection table");
        free(conns); free(ocd_nl_enc); free(ocd_nl_enc_participant); free(ocd_nl_calls); free(ocd_nl_pdms);
        ocd_nl_enc = ocd_nl_enc_participant = NULL; ocd_nl_calls = NULL; ocd_nl_pdms = NULL;
        return -1;
    }

    /* IPv6 and IPv4 on the one socket (listen.h). Named separately: "bind" on
     * the proto port is the one an operator can act on — the port is taken, or
     * is privileged and the unit lacks CAP_NET_BIND_SERVICE (ARCH-54) — and
     * lumping three calls under one message would hide which. */
    const char *op = "socket";
    int lfd = ocd_listen_bind(SOCK_STREAM, port, ocd_nl_dev_loopback(), &op);
    if (lfd < 0) {
        if (strcmp(op, "bind") == 0)
            fprintf(stderr, "openchimed: cannot start: bind port %d: %s\n",
                    port, strerror(errno));
        else
            NETLOOP_FAIL(op);
        ocd_nl_loop_state_free(conns); return -1;
    }
    if (listen(lfd, 128) < 0) {
        NETLOOP_FAIL("listen"); close(lfd); ocd_nl_loop_state_free(conns); return -1;
    }
    if (set_nonblock(lfd) < 0) {
        NETLOOP_FAIL("setting the listening socket non-blocking");
        close(lfd); ocd_nl_loop_state_free(conns); return -1;
    }
    if (g_view) __atomic_store_n(&g_view->proto_port, bound_port(lfd), __ATOMIC_RELEASE);

    int ep = epoll_create1(0);
    if (ep < 0) { NETLOOP_FAIL("epoll_create1"); close(lfd); ocd_nl_loop_state_free(conns); return -1; }
    int evfd = ocd_dbwriter_eventfd(dbw);
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    /* Work off the writer ending wakes the loop as a result would, so a
     * barrier waiting on it is answered (harness.h). */
    if (ocd_config_get()->dev.test_hooks) ocd_harness_work_wake_fd(evfd);
    /* Not reset here: work main began before the loop (the summaries'
     * bring-up, the enrollment claim) is still this daemon's, and ends on its
     * own; reset, its end would take the count below zero and no barrier
     * would be answered again. The in-process seam resets for itself. */
#endif
    ocd_nl_call_dbw = dbw;

    /* Attachment blob store (ARCH-70) + upload size cap (REQ-140). Bytes are
     * proxied through this loop to/from the store; keep it beside the daemon. */
    {
        const ocd_config *cfg = ocd_config_get();
        const char *bd = cfg->blob_dir;
        ocd_nl_blobs = ocd_blobstore_open(bd, cfg->s3.endpoint ? &cfg->s3 : NULL);
        ocd_nl_mail_storage();
        ocd_sum_set_blobs(ocd_nl_blobs);   /* a file's text, for its summary (OCW_SUM_FILE) */
        if (!ocd_nl_blobs) {
            /* The path is in the message because this is the failure that
             * actually happens: every path default points into `/data`, which
             * exists in the image and nowhere else, so it fires the moment the
             * daemon runs outside a container (CONFIG.md). */
            fprintf(stderr, "openchimed: cannot start: opening the blob store "
                            "at \"%s\": %s\n", bd ? bd : "(unset)", strerror(errno));
            close(ep); close(lfd); ocd_nl_loop_state_free(conns); return -1;
        }
        /* With S3 the blob directory is its cache (blobstore.cache.c): it keeps to
         * a share of the room above the pressure point, and attachments kept
         * on disk before S3 was turned on are queued for it, in the
         * background. Only a managed box with a store prefix has the store
         * swept of what no row names. */
        if (!ocd_blobstore_is_local(ocd_nl_blobs)) {
            ocd_blob_cache_policy cp;
            memset(&cp, 0, sizeof cp);
            cp.floor_bytes = cfg->storage.pressure_bytes;
            cp.share_pct = OCD_BLOB_CACHE_SHARE_PCT;
            if (cfg->deployment_mode == OCD_DEPLOY_MANAGED && cfg->s3.prefix && *cfg->s3.prefix) {
                cp.referenced = ocd_db_blob_referenced;
                cp.ref_ctx = (void *)cfg->db_path;
                cp.sweep_age_ms = OCD_BLOB_SWEEP_AGE_MS;
            }
            ocd_blobstore_cache_policy(ocd_nl_blobs, &cp);
        }
        ocd_nl_max_attach = OCW_MAX_ATTACHMENT_SIZE;
        ocd_nl_max_video  = cfg->max_video_size;

        /* Blob I/O runs here, off the net thread (ARCH-69): each in-flight
         * transfer holds a TLS session plus a chunk buffer, which has to stay
         * modest against the 256MB lean profile (REQ-210). */
        int nw = OCD_XFER_WORKERS;
        snprintf(ocd_nl_blob_dir, sizeof ocd_nl_blob_dir, "%s", bd);
        ocd_nl_spol = cfg->storage;
        memset(&ocd_nl_sstat, 0, sizeof ocd_nl_sstat);
        if (ocd_blobstore_is_local(ocd_nl_blobs)) {
            ocd_storage_sample(ocd_nl_blob_dir, ocd_nl_now_ms(), &ocd_nl_sstat);
            fprintf(stderr, "openchimed: storage maintenance every %llus, "
                            "max attachment age %llud, eviction %s, %llu MB free\n",
                    (unsigned long long)(ocd_nl_spol.interval_ms / 1000),
                    (unsigned long long)(ocd_nl_spol.max_age_ms / (24ull * 3600 * 1000)),
                    ocd_nl_spol.evict_enabled ? "on" : "off",
                    (unsigned long long)(ocd_nl_sstat.avail_bytes / (1024 * 1024)));
        } else {
            fprintf(stderr, "openchimed: storage maintenance every %llus, "
                            "max attachment age %llud; attachments in S3, the blob directory "
                            "its cache (%d%% of the free space above the pressure point)\n",
                    (unsigned long long)(ocd_nl_spol.interval_ms / 1000),
                    (unsigned long long)(ocd_nl_spol.max_age_ms / (24ull * 3600 * 1000)),
                    OCD_BLOB_CACHE_SHARE_PCT);
        }

        ocd_nl_xfers = ocd_xferpool_start(ocd_nl_blobs, nw);
        if (!ocd_nl_xfers) {
            fprintf(stderr, "openchimed: cannot start: starting %d transfer "
                            "worker(s): %s\n", nw, strerror(errno));
            ocd_sum_set_blobs(NULL);
            ocd_blobstore_close(ocd_nl_blobs); ocd_nl_blobs = NULL;
            close(ep); close(lfd); ocd_nl_loop_state_free(conns); return -1;
        }
    }

    /* Voice input's recognition worker (ARCH-112), its own thread beside
     * read-aloud's so a long render never delays someone mid-sentence. No engine
     * or an operator who turned it off means no worker, and CAPABILITIES then
     * leaves "stt" out. The model loads on the first segment. */
    int stt_eventfd = -1;
    {
        const ocd_config *cfg = ocd_config_get();
        if (ocd_nl_stt_engine && cfg->stt.enabled) {
            ocd_nl_stt = ocd_stt_worker_start(ocd_nl_stt_engine, (size_t)OCD_STT_QUEUE,
                                        (unsigned)OCD_STT_IDLE_SECS * 1000u);
            if (!ocd_nl_stt) {
                fprintf(stderr, "stt: cannot start the recognition worker; voice input is off\n");
            } else {
                stt_eventfd = ocd_stt_worker_eventfd(ocd_nl_stt);
                struct epoll_event sev;
                sev.events = EPOLLIN; sev.data.fd = stt_eventfd;
                epoll_ctl(ep, EPOLL_CTL_ADD, stt_eventfd, &sev);
                fprintf(stderr, "stt: voice input on, %s, queue %d, segments up to %ds, model idle %ds\n",
                        ocd_nl_stt_engine->version, OCD_STT_QUEUE, OCD_STT_MAX_SECS, OCD_STT_IDLE_SECS);
            }
        }
    }
    /* The export worker (ARCH-135), beside the transfer pool because it writes to
     * the same store. It runs only when the operator turned export on and this
     * daemon carries the codecs; its temporary files go in the data directory. */
    int export_eventfd = -1;
    ocd_nl_export_waits = NULL; ocd_nl_export_fresh = NULL; ocd_nl_export_req_seq = 0;
    {
        const ocd_config *cfg = ocd_config_get();
        if (cfg->export_h264.enabled && !ocd_nl_export_codecs) {
            fprintf(stderr, "export: OPENCHIME_H264_EXPORT is on, but this daemon was built without it (EXPORT=1); export is off\n");
        } else if (cfg->export_h264.enabled) {
            char tmp_dir[1100];
            snprintf(tmp_dir, sizeof tmp_dir, "%s/export", cfg->data_dir ? cfg->data_dir : ".");
            if (mkdir(tmp_dir, 0700) != 0 && errno != EEXIST)
                fprintf(stderr, "export: cannot make %s: %s\n", tmp_dir, strerror(errno));
            ocd_nl_export = ocd_export_worker_start(ocd_nl_export_codecs, ocd_nl_blobs, tmp_dir, NULL, NULL);
            if (!ocd_nl_export) {
                fprintf(stderr, "export: cannot start the export worker; export is off\n");
            } else {
                export_eventfd = ocd_export_worker_eventfd(ocd_nl_export);
                struct epoll_event xev;
                xev.events = EPOLLIN; xev.data.fd = export_eventfd;
                epoll_ctl(ep, EPOLL_CTL_ADD, export_eventfd, &xev);
                fprintf(stderr, "export: H.264 + MP3 export on (%s)\n", ocd_nl_export_codecs->version);
            }
        }
    }
    ocd_nl_callrec_fd = -1;
    /* The outgoing webhooks' worker wakes the loop when it finishes one. */
    ocd_nl_owh_taking = 0; ocd_nl_owh_last_take = 0;
    ocd_nl_feeds_taking = 0; ocd_nl_feeds_last_take = 0;
    ocd_nl_rn_held = NULL; ocd_nl_rn_fd = -1;
    ocd_nl_rn_sync(ep);
    ocd_nl_owh_fd = ocd_webhooks_out_eventfd(__atomic_load_n(&ocd_nl_owh, __ATOMIC_ACQUIRE));
    if (ocd_nl_owh_fd >= 0) {
        struct epoll_event oev;
        memset(&oev, 0, sizeof oev);
        oev.events = EPOLLIN; oev.data.fd = ocd_nl_owh_fd;
        epoll_ctl(ep, EPOLL_CTL_ADD, ocd_nl_owh_fd, &oev);
    }
    ocd_nl_apprt_start(ep, dbw);
    ocd_nl_tts_fresh = NULL;   /* another loop's store is not this one's */
    ocd_nl_tts_out = NULL; ocd_nl_n_tts_out = ocd_nl_cap_tts_out = 0; ocd_nl_tts_lookup_seq = 0;
    /* Read-aloud's render worker (ARCH-111), beside the transfer pool because it
     * writes to the same store. No engine (a daemon built without read-aloud) or
     * an operator who turned it off means no worker, and TTS_INFO then says the
     * feature is absent (REQ-295). The model itself loads on the first render. */
    int tts_eventfd = -1;
    {
        const ocd_config *cfg = ocd_config_get();
        if (ocd_nl_tts_engine && cfg->tts.enabled) {
            ocd_nl_tts = ocd_tts_worker_start(ocd_nl_tts_engine, ocd_nl_blobs, (size_t)OCD_TTS_QUEUE,
                                        (unsigned)OCD_TTS_IDLE_SECS * 1000u);
            if (!ocd_nl_tts) {
                fprintf(stderr, "tts: cannot start the render worker; read-aloud is off\n");
            } else {
                tts_eventfd = ocd_tts_worker_eventfd(ocd_nl_tts);
                struct epoll_event tev;
                tev.events = EPOLLIN; tev.data.fd = tts_eventfd;
                epoll_ctl(ep, EPOLL_CTL_ADD, tts_eventfd, &tev);
                fprintf(stderr, "tts: read-aloud on, %d voices, queue %d, model idle %ds\n",
                        ocd_nl_tts_engine->voices, OCD_TTS_QUEUE, OCD_TTS_IDLE_SECS);
                /* WARM THE AUDITIONS. Every voice auditions with the same
                 * sentence, so there are exactly `voices` renderings to have, and
                 * having them is the difference between Play answering in a
                 * database read and answering in two seconds of model time
                 * (REQ-292). Done through the ordinary preview job, so a
                 * rendering that already exists is a probe and nothing more --
                 * the work happens once per deployment, not once per start. */
                if (ocd_nl_tts_engine->preview && ocd_nl_tts_engine->preview[0])
                    fprintf(stderr, "tts: checking %d voice auditions are rendered\n", ocd_nl_tts_warm(dbw));
            }
        } else {
            fprintf(stderr, "tts: read-aloud off\n");
        }
    }

    /* Send-time data-loss prevention (DLP.md): its workers, beside the transfer
     * pool because they read uploads from the same store. */
    ocd_nl_dlp_start(dbw, 1);
    if (ocd_nl_dlp_fd >= 0) {
        struct epoll_event dev;
        memset(&dev, 0, sizeof dev);
        dev.events = EPOLLIN; dev.data.fd = ocd_nl_dlp_fd;
        epoll_ctl(ep, EPOLL_CTL_ADD, ocd_nl_dlp_fd, &dev);
    }

    /* Per-webhook rate limit (REQ-170); best-effort — if allocation fails the
     * endpoint still works, just unthrottled. */
    ocd_nl_webhook_rl = ocd_ratelimit_new(WEBHOOK_RATE_MAX, WEBHOOK_RATE_WINDOW, 1024);
    ocd_nl_proof_rl = ocd_ratelimit_new(PROOF_RATE_MAX, PROOF_RATE_WINDOW, 256);
    ocd_nl_mcp_fail_rl = ocd_ratelimit_new(MCP_FAIL_MAX, MCP_FAIL_WINDOW, 1024);
    ocd_nl_oa_reg_rl = ocd_ratelimit_new(MCP_FAIL_MAX, MCP_FAIL_WINDOW, 1024);
    ocd_nl_oa_begin_rl = ocd_ratelimit_new(MCP_FAIL_MAX, MCP_FAIL_WINDOW, 1024);
    ocd_nl_devcodes = ocd_devcodes_new();
    ocd_nl_websteps = ocd_websteps_new();
    if (ocd_nl_devcodes) {
        ocd_devcodes_set_ttl(ocd_nl_devcodes, __atomic_load_n(&ocd_nl_device_ttl_ms, __ATOMIC_RELAXED));
        ocd_devcodes_set_interval(ocd_nl_devcodes, __atomic_load_n(&ocd_nl_device_interval_s, __ATOMIC_RELAXED));
    }
    ocd_nl_device_rl = ocd_ratelimit_new(DEVICE_LOOKUPS_MAX, DEVICE_LOOKUPS_WINDOW, 1024);

    /* Per-source-IP concurrent-connection cap (config.h; development mode
     * may change it, 0 disabling it). Blunts a connection-exhaustion flood from one
     * host while staying generous enough for a large office behind one NAT.
     * The global cap is NETLOOP_MAX_FD. */
    int max_per_ip = ocd_config_get()->max_conns_per_ip;
    /* The send rate cap (REQ-190), read once as the per-address cap is, and
     * given to each connection: OCD_SEND_RATE_MAX unless development mode sets
     * OPENCHIME_DEV_SEND_RATE (0: none). */
    uint32_t send_rate_max = (uint32_t)ocd_config_get()->send_rate_max;
    /* Parsed once; main refuses to start on a list it cannot read, so NULL here is
     * the empty list and nobody is trusted. */
    ocd_trusted_proxies *trusted = ocd_trusted_proxies_parse(ocd_config_get()->trusted_proxies, NULL, 0);
    /* The allowed networks (REQ-192), likewise read once; unset or empty is no
     * list, and everyone is served. */
    const char *nets = ocd_config_get()->allowed_networks;
    ocd_trusted_proxies *allowed = nets && nets[0] ? ocd_trusted_proxies_parse(nets, NULL, 0) : NULL;

    /* The plaintext health port (ARCH-25), served by the same HTTP stack on the
     * same I/O threads. It answers only while this loop serves: a daemon that
     * cannot start never reports healthy. One that will not bind is said and
     * is not fatal -- the workspace serves without its probe, as it always has. */
    int hfd = -1;
    int hport = __atomic_load_n(&g_health_port, __ATOMIC_RELAXED);
    if (hport >= 0) {
        const char *hop = "socket";
        hfd = ocd_listen_bind(SOCK_STREAM, hport, ocd_nl_dev_loopback(), &hop);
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

    int xfd = ocd_xferpool_eventfd(ocd_nl_xfers);
    ev.events = EPOLLIN; ev.data.fd = xfd;
    epoll_ctl(ep, EPOLL_CTL_ADD, xfd, &ev);

    /* Call media: the relay, on this loop (relay.h). A socket it cannot run on
     * leaves calls refused, which is said once, here. */
    ocd_nl_relay = NULL;
    ocd_nl_relay_ctx = (relay_ctx){ ep, conns };
    ocd_nl_rec_conns = conns; ocd_nl_rec_ep = ep;   /* the Recorder sends to them (CALLS.md §8) */
    ocd_nl_loop_udp_port = __atomic_load_n(&ocd_nl_audio_udp_port, __ATOMIC_RELAXED);
    ocd_nl_loop_udp = __atomic_exchange_n(&ocd_nl_audio_udp, -1, __ATOMIC_ACQ_REL);
    if (ocd_nl_loop_udp >= 0) {
        ocd_relay_hooks rh = { ocd_nl_relay_gone, ocd_nl_relay_tcp_send, ocd_nl_relay_record };
        ocd_nl_relay = ocd_relay_open(ocd_nl_loop_udp, &rh, &ocd_nl_relay_ctx);
        if (ocd_nl_relay) {
            ev.events = EPOLLIN; ev.data.fd = ocd_nl_loop_udp;
            epoll_ctl(ep, EPOLL_CTL_ADD, ocd_nl_loop_udp, &ev);
        } else {
            fprintf(stderr, "netloop: the call relay could not start; calls are off\n");
        }
    }
    /* The recordings' worker (CALLS.md §8), where calls may be recorded here,
     * which needs the relay up: it makes each stopped recording from its
     * spool, and those the daemon stopped in the middle of are given it again
     * now -- not at the first recording to stop after this start. */
    ocd_nl_callrec_ensure(ep, dbw);

    /* The indexes. Twice the connections the table can hold, so neither map
     * passes half full (idmap.h); a user needs a connection to be in the
     * second. A failure here unwinds through the ordinary shutdown below. */
    ocd_nl_live = calloc(LIVE_CAP, sizeof *ocd_nl_live);
    ocd_nl_nlive = 0;
    int indexed = ocd_nl_live && ocd_idmap_init(&ocd_nl_by_id, 2 * NETLOOP_MAX_FD) == 0 &&
                  ocd_idmap_init(&ocd_nl_by_user, 2 * NETLOOP_MAX_FD) == 0 && ocd_srccount_init(&ocd_nl_by_src, 2 * NETLOOP_MAX_FD) == 0;
    if (!indexed) NETLOOP_FAIL("allocating the connection indexes");
    /* The I/O threads (ARCH-22): every accepted socket is theirs from here. */
    ocd_nl_sites_init();
    /* A demo workspace counts its day (demolimits.h). The loop that makes the
     * counts frees them when it stops; no other loop touches them. */
    int own_demo_limits = 0;
    if (ocd_config_get()->mode == OCD_MODE_DEMO && !ocd_nl_demo_limits) {
        ocd_nl_demo_limits = ocd_dl_new();
        own_demo_limits = 1;
    }
    g_io = indexed ? ocd_ioloop_start(IO_THREADS, tls, trusted, &ocd_nl_tls_site, &ocd_nl_health_site) : NULL;
    int iofd = -1;
    if (indexed && !g_io) { NETLOOP_FAIL("starting the I/O threads"); indexed = 0; }
    if (g_io) {
        iofd = ocd_ioloop_eventfd(g_io);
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
    while (indexed && !__atomic_load_n(stop, __ATOMIC_ACQUIRE)) {
        if (turn_start) stats_turn(mono_us() - turn_start);
        ocd_nl_live_compact();   /* between turns: nothing is walking the list */
        /* Work carried over from the last turn is not waited for. */
        /* A presence change a DND edit made waits for no timeout either: it is
         * sent at the start of the next turn (ocd_nl_expire_snoozes). */
        ocd_nl_mail_sync(ep);
        ocd_nl_hfw_sync(ep);     /* a forwarding worker started since: its requests wake this loop too */
        int nfds = epoll_wait(ep, events, 64,
                              (db_more || xfer_more || relay_more || io_more || ocd_nl_dnd_dirty) ? 0 : 500);
        turn_start = mono_us();
        /* Every tick, timeout included — a quiet box must still be maintained. */
        ocd_nl_loop_sweeps(ep, conns, dbw, &last_sweep);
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
                io_more = 1;   /* handled after the events, IO_BUDGET at a time */
                continue;
            }

            if (ocd_nl_relay && fd == ocd_nl_loop_udp) {
                relay_more = 1;   /* relayed after the events, RELAY_BUDGET at a time */
                continue;
            }

            if (fd == evfd) {
                uint64_t cnt;
                while (read(evfd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
                db_more = 1;   /* delivered after the events, RESULT_BUDGET at a time */
                continue;
            }

            if (fd == stt_eventfd) {
                uint64_t cnt;
                while (read(stt_eventfd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
                ocd_nl_deliver_stt_results(ep, conns, dbw);
                continue;
            }
            if (ocd_nl_rn_fd >= 0 && fd == ocd_nl_rn_fd) {
                uint64_t cnt;
                while (read(ocd_nl_rn_fd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
                ocd_nl_deliver_release_notes(ep, conns);
                continue;
            }
            if (ocd_nl_mail_fd >= 0 && fd == ocd_nl_mail_fd) { ocd_nl_mail_drain(ep, conns, dbw); continue; }
            if (ocd_nl_hfw_fd >= 0 && fd == ocd_nl_hfw_fd) {
                ocd_nl_hfw_drain(ep, conns, dbw);
                continue;
            }
            if (ocd_nl_apprt_fd >= 0 && fd == ocd_nl_apprt_fd) { ocd_nl_apprt_drain(ep, conns, dbw); continue; }
            if (ocd_nl_owh_fd >= 0 && fd == ocd_nl_owh_fd) {
                uint64_t cnt;
                while (read(ocd_nl_owh_fd, &cnt, sizeof cnt) > 0) { /* drain: ocd_nl_owh_tick reads the results */ }
                continue;
            }
            if (ocd_nl_callrec_fd >= 0 && fd == ocd_nl_callrec_fd) {
                uint64_t cnt;
                while (read(ocd_nl_callrec_fd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
                ocd_nl_deliver_callrec_results(dbw);
                continue;
            }
            if (export_eventfd >= 0 && fd == export_eventfd) {
                uint64_t cnt;
                while (read(export_eventfd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
                ocd_nl_deliver_export_results(ep, conns, dbw);
                continue;
            }
            if (fd == tts_eventfd) {
                uint64_t cnt;
                while (read(tts_eventfd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
                ocd_nl_deliver_tts_results(ep, conns, dbw);
                continue;
            }
            if (ocd_nl_dlp_fd >= 0 && fd == ocd_nl_dlp_fd) {
                uint64_t cnt;
                while (read(ocd_nl_dlp_fd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
                ocd_nl_dlp_deliver(ep, conns, dbw);
                continue;
            }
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
            ocd_io_event *e = NULL;
            while (k < IO_BUDGET && (e = ocd_ioloop_next(g_io)) != NULL) {
                k++;
                ocd_nl_on_io_event(ep, conns, dbw, e, max_per_ip, allowed);
            }
            io_more = k == IO_BUDGET;
        }

        /* Call media, bounded like everything else, so a burst of it cannot keep
         * the turn from ending: what is left is relayed next turn, first. */
        if (relay_more) {
            relay_more = ocd_relay_on_readable(ocd_nl_relay, RELAY_BUDGET);
            if (g_view) __atomic_store_n(&g_view->relay_received, ocd_relay_received(ocd_nl_relay), __ATOMIC_RELEASE);
        }

        /* Results, bounded: what is left waits for the next turn, which then does
         * not sleep (db_more / xfer_more). */
        if (db_more) {
            int k = 0;
            ocd_dbres *r = NULL;
            while (k < RESULT_BUDGET && (r = ocd_dbwriter_next_result(dbw)) != NULL) {
                k++;
                __atomic_add_fetch(&ocd_nl_stats.results, 1, __ATOMIC_RELAXED);
                if (r->type == OCD_RES_BACKFILL_OK) { ocd_nl_backfill_accept(ep, conns, r); continue; }
                ocd_nl_deliver_result(ep, conns, dbw, r);
                ocd_nl_close_revoked(ep, conns, r);
                ocd_dbres_free(r);
            }
            db_more = k == RESULT_BUDGET;
        }
        if (xfer_more) {
            int k = 0;
            ocd_xfer_job *xj = NULL;
            while (k < XFER_BUDGET && (xj = ocd_xferpool_next_result(ocd_nl_xfers)) != NULL) {
                k++;
                ocd_nl_deliver_xfer_result(ep, conns, dbw, xj);
                ocd_xfer_job_free(xj);
            }
            xfer_more = k == XFER_BUDGET;
        }
        /* Everything queued is delivered: a SYNC with nothing left outstanding
         * is answered (test hooks), and the answer handed over now -- a job
         * that sent nothing back leaves nothing else to carry it. */
        if (!io_more && !db_more && !xfer_more && ocd_nl_syncs_pending)
            for (int fd = 0; fd < NETLOOP_MAX_FD; fd++)
                if (conns[fd] && (conns[fd]->sync_pending || conns[fd]->clock_pending) &&
                    (ocd_nl_sync_try(conns[fd], dbw) != 0 || ocd_nl_flush_out(conns[fd]) < 0))
                    ocd_nl_conn_close(ep, conns, fd);
    }

    /* What waits for a content check is refused, before the connections it
     * would answer close (DLP.md). */
    if (ocd_nl_dlp_fd >= 0) epoll_ctl(ep, EPOLL_CTL_DEL, ocd_nl_dlp_fd, NULL);
    ocd_nl_dlp_stop(ep, conns, dbw);
    for (int fd = 0; fd < NETLOOP_MAX_FD; fd++)
        if (conns[fd]) ocd_nl_conn_close(ep, conns, fd);
    /* Stop the workers before the store they borrow; this also drains any
     * fire-and-forget cleanup the closes above just queued. */
    ocd_stt_worker_stop(ocd_nl_stt);
    ocd_nl_stt = NULL;
    for (stt_pend *x = ocd_nl_stt_pend, *next; x; x = next) { next = x->next; ocd_nl_stt_free(x); }
    ocd_nl_stt_pend = NULL;
    /* Before the store it writes to, like the transfer pool. */
    ocd_callrec_worker_stop(ocd_nl_callrec);
    ocd_nl_callrec = NULL;
    ocd_nl_callrec_fd = -1;
    ocd_nl_rn_leave(ep);
    if (ocd_nl_owh_fd >= 0) epoll_ctl(ep, EPOLL_CTL_DEL, ocd_nl_owh_fd, NULL);
    ocd_nl_apprt_stop(ep);
    if (ocd_nl_hfw_fd >= 0) epoll_ctl(ep, EPOLL_CTL_DEL, ocd_nl_hfw_fd, NULL);
    ocd_nl_hfw_fd = -1;
    if (ocd_nl_mail_fd >= 0) epoll_ctl(ep, EPOLL_CTL_DEL, ocd_nl_mail_fd, NULL);
    ocd_nl_mail_fd = -1;
    ocd_nl_owh_fd = -1;
    for (owh_wait *x = ocd_nl_owh_waits, *next; x; x = next) { next = x->next; ocd_nl_owh_wait_free(x); }
    ocd_nl_owh_waits = NULL;
    ocd_export_worker_stop(ocd_nl_export);
    ocd_nl_export = NULL;
    for (export_wait *wt = ocd_nl_export_waits, *next; wt; wt = next) { next = wt->next; free(wt); }
    ocd_nl_export_waits = NULL;
    for (export_fresh *f = ocd_nl_export_fresh, *next; f; f = next) { next = f->next; free(f); }
    ocd_nl_export_fresh = NULL;
    /* Before the store it writes to, like the transfer pool. */
    ocd_tts_worker_stop(ocd_nl_tts);
    ocd_nl_tts = NULL;
    for (tts_wait *wt = ocd_nl_tts_waits, *next; wt; wt = next) { next = wt->next; free(wt); }
    ocd_nl_tts_waits = NULL;
    for (tts_fresh *f = ocd_nl_tts_fresh, *next; f; f = next) { next = f->next; free(f); }
    ocd_nl_tts_fresh = NULL;
    free(ocd_nl_tts_out); ocd_nl_tts_out = NULL; ocd_nl_n_tts_out = ocd_nl_cap_tts_out = 0;
    ocd_xferpool_stop(ocd_nl_xfers);
    ocd_nl_xfers = NULL;
    ocd_sum_set_blobs(NULL);
    ocd_blobstore_close(ocd_nl_blobs);
    ocd_nl_blobs = NULL;
    ocd_ratelimit_free(ocd_nl_webhook_rl);
    ocd_devcodes_free(ocd_nl_devcodes);
    ocd_nl_devcodes = NULL;
    ocd_websteps_free(ocd_nl_websteps);
    ocd_nl_websteps = NULL;
    ocd_ratelimit_free(ocd_nl_device_rl);
    ocd_nl_device_rl = NULL;
    ocd_ratelimit_free(ocd_nl_proof_rl);
    ocd_ratelimit_free(ocd_nl_mcp_fail_rl);
    ocd_nl_mcp_fail_rl = NULL;
    ocd_nl_oa_fetches_wait();   /* a metadata document's fetch hands its result to the writer: done before it stops */
    ocd_ratelimit_free(ocd_nl_oa_reg_rl);
    ocd_nl_oa_reg_rl = NULL;
    ocd_ratelimit_free(ocd_nl_oa_begin_rl);
    ocd_nl_oa_begin_rl = NULL;
    free(ocd_nl_mcp_toks);
    ocd_nl_mcp_toks = NULL;
    ocd_nl_mcp_ntoks = 0;
    ocd_nl_webapi_reset();
    ocd_nl_proof_rl = NULL;
    ocd_nl_webhook_rl = NULL;
    ocd_trusted_proxies_free(trusted);
    ocd_trusted_proxies_free(allowed);
    ocd_relay_close(ocd_nl_relay);
    ocd_nl_relay = NULL;
    if (ocd_nl_loop_udp >= 0) {   /* give the socket back, unless another was set meanwhile */
        int none = -1;
        __atomic_compare_exchange_n(&ocd_nl_audio_udp, &none, ocd_nl_loop_udp, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        ocd_nl_loop_udp = -1;
    }
    close(ep);
    close(lfd);
    if (hfd >= 0) close(hfd);
    ocd_nl_loop_state_free(conns);
    free(ocd_nl_live); ocd_nl_live = NULL; ocd_nl_nlive = 0;
    /* The day's demo counts are this loop's: a loop started after it, in
     * another mode, counts nothing (demolimits.h). Only the loop that made
     * them clears them, so a loop that never did writes nothing here. */
    if (own_demo_limits) { ocd_dl_free(ocd_nl_demo_limits); ocd_nl_demo_limits = NULL; }
    ocd_ioloop_stop(g_io);   /* after the closes above: it closes their sockets */
    g_io = NULL;
    ocd_idmap_free(&ocd_nl_by_id);
    ocd_idmap_free(&ocd_nl_by_user);
    ocd_srccount_free(&ocd_nl_by_src);
    fprintf(stderr, "netloop: stopped\n");
    return indexed ? 0 : -1;
}

/* Percent-encode everything but RFC 3986's unreserved set. -1 if it won't fit. */
int ocd_nl_pct_append(char *out, size_t cap, size_t *o, const char *in, size_t n) {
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

void ocd_netloop_set_direct(struct ocd_oidcrp *rp, const ocd_oidc_connect *conns, int n) {
    ocd_nl_rp = rp;
    ocd_nl_n_direct = n < 0 ? 0 : n > OCD_OIDC_MAX_CONNECT ? OCD_OIDC_MAX_CONNECT : n;
    for (int i = 0; i < ocd_nl_n_direct; i++) {
        ocd_nl_direct[i] = conns[i];
        memset(ocd_nl_direct[i].secret, 0, sizeof ocd_nl_direct[i].secret);   /* the worker's alone */
    }
}

/* 32 random bytes, base64url. 0 or -1. */
int ocd_nl_rand64(char out[48]) {
    uint8_t raw[32];
    char enc[48];
    if (ocd_rand_bytes(raw, sizeof raw) != 0) return -1;
    size_t n = ocd_base64url_encode(raw, sizeof raw, enc);
    ocx_e2e_wipe(raw, sizeof raw);
    if (n == 0 || n >= 48) return -1;
    memcpy(out, enc, n + 1);
    return 0;
}

void ocd_netloop_set_demo_terms(const char *url) {
    const char *copy = url && *url ? strdup(url) : NULL;
    __atomic_store_n(&ocd_nl_demo_terms, copy, __ATOMIC_RELEASE);
}

void ocd_netloop_set_passkey_names(const char *names) {
    const char *copy = names && *names ? strdup(names) : NULL;
    if (names && *names && !copy) return;   /* out of memory: the names stay as they were */
    __atomic_store_n(&ocd_nl_pk_names, copy, __ATOMIC_RELEASE);
}

void ocd_netloop_set_audio(int udp_fd, uint16_t udp_port) {
    __atomic_store_n(&ocd_nl_audio_udp_port, udp_port, __ATOMIC_RELAXED);
    __atomic_store_n(&ocd_nl_audio_udp, udp_fd, __ATOMIC_RELEASE);
}

void ocd_netloop_set_health_port(int port) {
    __atomic_store_n(&g_health_port, port, __ATOMIC_RELAXED);
}

void ocd_netloop_set_relay_silence_ms(uint64_t ms) {
    __atomic_store_n(&ocd_nl_relay_silence_ms, ms, __ATOMIC_RELAXED);
}

void ocd_netloop_set_call_grace_ms(uint64_t ms) {
    __atomic_store_n(&ocd_nl_call_grace_ms, ms, __ATOMIC_RELAXED);
}

void ocd_netloop_set_seen_ms(uint64_t ms) {
    __atomic_store_n(&ocd_nl_seen_ms, ms, __ATOMIC_RELAXED);
}

void ocd_netloop_set_unauthed_ms(uint64_t ms) {
    __atomic_store_n(&ocd_nl_unauthed_ms, ms, __ATOMIC_RELAXED);
}

void ocd_netloop_set_presence_rate_ms(uint32_t ms) {
    __atomic_store_n(&ocd_nl_presence_rate_ms, ms, __ATOMIC_RELAXED);
}

void ocd_netloop_set_push(struct ocd_push *push) {
    __atomic_store_n(&ocd_nl_push, push, __ATOMIC_RELEASE);
}

void ocd_netloop_set_email(struct ocd_email *e, const uint8_t link_key[32]) {
    static uint8_t kept[32];
    if (link_key) memcpy(kept, link_key, sizeof kept);
    __atomic_store_n(&ocd_nl_mail_key, link_key ? kept : NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&ocd_nl_email, e, __ATOMIC_RELEASE);
}

void ocd_netloop_set_hookfwd(struct ocd_hookfwd *h) {
    __atomic_store_n(&ocd_nl_hfw, h, __ATOMIC_RELEASE);
}

void ocd_netloop_set_central_invites(struct ocd_central_invites *ci) {
    __atomic_store_n(&ocd_nl_central_invites, ci, __ATOMIC_RELEASE);
}

void ocd_netloop_set_webhooks_out(struct ocd_webhooks_out *o) {
    __atomic_store_n(&ocd_nl_owh, o, __ATOMIC_RELEASE);
}

void ocd_netloop_set_release_notes(struct ocd_release_notes_worker *w) {
    pthread_mutex_lock(&g_rn_set_mu);
    pthread_mutex_lock(&ocd_nl_rn_mu);
    ocd_release_notes_worker *old = ocd_nl_rn;
    if (old != w) {
        ocd_nl_rn = w;
        ocd_nl_rn_old_left = ocd_nl_rn_holders;
        ocd_nl_rn_holders = 0;
        /* Each loop holding the old worker has its eventfd in its epoll set:
         * a count there wakes it to let go. */
        int efd = ocd_release_notes_eventfd(old);
        if (efd >= 0 && ocd_nl_rn_old_left) { uint64_t one = 1; ssize_t wr = write(efd, &one, sizeof one); (void)wr; }
        /* The test seam on this thread cannot take a turn while its own thread
         * waits here, so if it holds the old worker it lets go of it now. */
        if (ocd_nl_seam && ocd_nl_rn_held == old) ocd_nl_rn_let_go(ocd_nl_seam_ep());
        while (ocd_nl_rn_old_left) pthread_cond_wait(&ocd_nl_rn_cv, &ocd_nl_rn_mu);
    }
    pthread_mutex_unlock(&ocd_nl_rn_mu);
    pthread_mutex_unlock(&g_rn_set_mu);
}

unsigned ocd_netloop_release_notes_holders(void) {
    pthread_mutex_lock(&ocd_nl_rn_mu);
    unsigned n = ocd_nl_rn_holders + ocd_nl_rn_old_left;
    pthread_mutex_unlock(&ocd_nl_rn_mu);
    return n;
}

void ocd_netloop_set_enrollment(const char *audience, const char *privkey_pem) {
    if (!audience || !privkey_pem) {
        __atomic_store_n(&ocd_nl_enroll, NULL, __ATOMIC_RELEASE);
        return;
    }
    g_enroll_slot.audience = audience;
    g_enroll_slot.privkey = privkey_pem;
    __atomic_store_n(&ocd_nl_enroll, &g_enroll_slot, __ATOMIC_RELEASE);
}

/* Called once, when the listener takes connections and the loop is about to
 * serve its first cycle. */

void ocd_netloop_set_ready(void (*ready)(void *ctx), void *ctx) {
    g_ready = ready;
    g_ready_ctx = ctx;
}

/* Set from the thread that brings summaries up once the model has answered, and
 * read by the loop: published atomically. */
void ocd_netloop_set_summary(struct ocd_sum_worker *w) { __atomic_store_n(&ocd_nl_sum, w, __ATOMIC_RELEASE); }

void ocd_netloop_summary_starting(void) { __atomic_store_n(&ocd_nl_sum_starting, 1, __ATOMIC_RELEASE); }

void ocd_netloop_summary_failed(void) {
    __atomic_store_n(&ocd_nl_sum_starting, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&ocd_nl_sum_failed_pending, 1, __ATOMIC_RELEASE);
}

void ocd_netloop_set_export(const struct ocd_export_codecs *codecs) { ocd_nl_export_codecs = codecs; }

void ocd_netloop_set_tts(const struct ocd_tts_engine *engine) {
    ocd_nl_tts_engine = engine;
}

void ocd_netloop_set_stt(const struct ocd_stt_engine *engine) {
    ocd_nl_stt_engine = engine;
}

void ocd_netloop_set_unfurler(struct ocd_unfurler *u) {
    ocd_nl_unfurler = u;
}

/* The wall clock, in ms: what a recording's spool is stamped with. */
uint64_t ocd_nl_wall_ms(void) {
    return ocs_clock_wall_ms();
}

void ocd_netloop_set_callrec(const struct ocd_callrec_codecs *codecs) { ocd_nl_callrec_codecs = codecs; }

void ocd_netloop_hold_callrec(int on) { __atomic_store_n(&ocd_nl_callrec_held, on ? 1 : 0, __ATOMIC_RELEASE); }

/* Append + flush to a connection (closes it on error). Defined below; declared
 * here for the call roster helpers.
 *
 * Append encoded bytes to a connection and try to flush; close it on error. */
void ocd_nl_send_bytes(int ep, conn **conns, int fd, const uint8_t *buf, size_t len) {
    conn *c = conns[fd];
    if (!c) return;
    if (ocd_nl_out_append(c, buf, len) != 0 || ocd_nl_flush_out(c) < 0) {
        ocd_nl_conn_close(ep, conns, fd);
        return;
    }
    ocd_nl_update_interest(ep, c);
}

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
void ocd_nl_hex_encode(const uint8_t *in, size_t n, char *out) {
    static const char H[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[2 * i] = H[in[i] >> 4]; out[2 * i + 1] = H[in[i] & 15]; }
    out[2 * n] = '\0';
}

int ocd_nl_hex_decode(const char *hex, size_t hexlen, uint8_t *out, size_t outcap) {
    if (hexlen % 2 != 0 || hexlen / 2 > outcap) return -1;
    for (size_t i = 0; i < hexlen; i += 2) {
        int hi = hexval(hex[i]), lo = hexval(hex[i + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i / 2] = (uint8_t)((hi << 4) | lo);
    }
    return (int)(hexlen / 2);
}

const char *ocd_nl_workspace_address_now(const ocd_config *cfg) {
    if (cfg->workspace_address && cfg->workspace_address[0]) return cfg->workspace_address;
    return __atomic_load_n(&g_adopted, __ATOMIC_ACQUIRE);
}

void ocd_netloop_set_adopted_address(const char *name) {
    const char *copy = name && *name ? strdup(name) : NULL;
    if (name && *name && !copy) return;   /* out of memory: the address stays as it was */
    __atomic_store_n(&g_adopted, copy, __ATOMIC_RELEASE);
    ocd_nl_landing_publish();
}

/* One event from the I/O threads (ioloop.h). */
void ocd_nl_on_io_event(int ep, conn **conns, ocd_dbwriter *dbw, ocd_io_event *e, int max_per_ip,
                        const ocd_trusted_proxies *allowed) {
    conn *c = ocd_nl_find_by_id(conns, e->conn_id);
    if (!c || c->fd != e->fd) { ocd_io_event_free(e); return; }   /* closed meanwhile */
    int fd = c->fd;
    switch (e->kind) {
    case OCD_IO_SOURCE:
        /* A forwarder's connection is counted against the client its header
         * named, itself included, before any handshake is spent on it. */
        if (e->source[0]) {
            ocd_nl_src_count_del(c);
            memcpy(c->source, e->source, sizeof c->source);
            ocd_nl_src_count_add(c);
        }
        ocd_io_event_free(e);
        /* The client the header named is held to the allowed networks, still
         * before TLS; a LOCAL header (the forwarder's own health check) left the
         * forwarder's address, and the forwarder is judged. */
        if (!ocd_nl_network_allowed_text(allowed, c->source)) {
            ocd_nl_network_refused(c->source);
            ocd_nl_conn_close(ep, conns, fd);
        } else if (max_per_ip > 0 && ocd_nl_conns_from_ip(conns, c->source) > max_per_ip) ocd_nl_conn_close(ep, conns, fd);
        else if (!ocd_nl_seam) ocd_ioloop_proceed(g_io, c->conn_id, fd);
        return;
    case OCD_IO_OPENED:
        c->state = CONN_ESTABLISHED;
        if (e->http == 2) {
            /* The web widget's WebSocket (WEB-WIDGET.md): its frames are the
             * widget's JSON, never the protocol. */
            c->http = 0;
            c->widget_ws = 1;
            ocd_nl_widget_ws_opened(ep, conns, c, e->data, e->len);
            ocd_io_event_free(e);
            return;
        }
        if (e->http == 3) {
            /* An app's Socket Mode connection: JSON, never the protocol. */
            c->http = 0;
            c->app_ws = 1;
            ocd_nl_appsock_opened(ep, conns, dbw, c, e->data, e->len);
            ocd_io_event_free(e);
            return;
        }
        c->http = e->http;
        if (!e->http && e->len && e->len < sizeof c->ws_host) {
            memcpy(c->ws_host, e->data, e->len); c->ws_host[e->len] = '\0';
        }
        ocd_io_event_free(e);
        return;
    case OCD_IO_FRAME:
        if (c->http) { ocd_io_event_free(e); return; }
        if (c->app_ws) {
            int ar = ocd_nl_appsock_frame(ep, conns, dbw, c, e->data, e->len);
            ocd_io_event_free(e);
            if (ar < 0) { ocd_nl_flush_out(c); ocd_nl_conn_close(ep, conns, fd); }
            return;
        }
        if (c->widget_ws) {
            int wr = ocd_nl_widget_ws_frame(ep, conns, c, dbw, e->data, e->len);
            ocd_io_event_free(e);
            if (wr < 0) { ocd_nl_flush_out(c); ocd_nl_conn_close(ep, conns, fd); }
            return;
        }
        if (c->fq_tail) c->fq_tail->next = e; else c->fq_head = e;
        c->fq_tail = e;
        if (ocd_nl_drain_frames(ep, conns, c, dbw) < 0) { ocd_nl_flush_out(c); ocd_nl_conn_close(ep, conns, fd); return; }
        break;
    case OCD_IO_HTTP_REQ: {
        int rc = c->http ? ocd_nl_on_http_req(c, e, dbw) : 0;
        ocd_io_event_free(e);
        if (rc < 0) { ocd_nl_flush_out(c); ocd_nl_conn_close(ep, conns, fd); return; }
        break;
    }
    case OCD_IO_BODY: {
        /* A piece of a streamed request's body: an upload through the API. */
        int rc = c->wa ? ocd_nl_webapi_body(ep, conns, dbw, c, e->data, e->len) : -1;
        ocd_io_event_free(e);
        if (!conns[fd]) return;
        if (rc < 0) { ocd_nl_conn_close(ep, conns, fd); return; }
        break;
    }
    case OCD_IO_WRITTEN:
        if (e->written > c->written_total) c->written_total = e->written;
        ocd_io_event_free(e);
        ocd_nl_download_pump(c);   /* refill an active download as the socket drains */
        /* A file sent over HTTP ends with its connection, once all is written. */
        if (ocd_nl_webapi_sent(c)) { ocd_nl_conn_close(ep, conns, fd); return; }
        if (ocd_nl_backfill_pump(c) < 0) { ocd_nl_conn_close(ep, conns, fd); return; }
        break;
    case OCD_IO_CLOSED:
        ocd_io_event_free(e);
        ocd_nl_conn_close(ep, conns, fd);
        return;
    }
    if (!conns[fd]) return;
    if (ocd_nl_flush_out(c) < 0) { ocd_nl_conn_close(ep, conns, fd); return; }
    ocd_nl_update_interest(ep, c);
}

static void result_list_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice none = { NULL, 0 };
    ocw_error e = { r->err_code, 0, none, ocw_slice_str("listing refused") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

static void result_reply_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Ack the sender; then, unless it was an idempotent replay, fan the reply
     * out as a THREAD_REPLY (never to the main scroll, REQ-060). */
    /* A reply nobody asked for is a scheduled one: drain the backlog, as
     * SEND_OK does. */
    if (r->conn_id == 0) ocd_nl_sched_more = 1;
    conn *sender = ocd_nl_find_by_id(conns, r->conn_id);
    if (sender) {
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_send_ack ack;
        memcpy(ack.idem, r->idem, OCD_IDEM_LEN);
        ack.channel_id = r->channel_id;
        ack.message_id = r->message_id;
        ack.server_time = r->server_time;
        ocw_encode_send_ack(&w, OCW_PROTOCOL_VERSION, &ack);
        ocd_nl_send_bytes(ep, conns, sender->fd, ocd_nl_enc, w.len);
    }
    if (!r->duplicate) {
        /* `participant` is per-RECIPIENT (REQ-061, ARCH-104) — the only
         * field on a fan-out frame that is. It is a boolean, so the frame
         * is encoded twice rather than once per member: two encodes for a
         * channel of any size, and the loop below picks the one that
         * matches. Designated initialisers, because a positional list over
         * a struct that just grew a field shifts every later value with no
         * compiler error at all. */
        ocw_slice body = { r->body, r->body_len };
        ocw_thread_reply tr = { .message_id  = r->message_id,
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
                               .via = ocw_slice_str(r->via ? r->via : ""),
                               /* The name and icon an app posted it under. */
                               .author_name = ocw_slice_str(r->author_name ? r->author_name : ""),
                               .author_icon = ocw_slice_str(r->author_icon ? r->author_icon : "") };
        tr.n_attach = ocd_nl_fill_attach_entries(tr.attach, r->attach, r->n_attach);

        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_encode_thread_reply(&w, OCW_PROTOCOL_VERSION, &tr);
        size_t out_len = w.len;

        ocw_wbuf pw;
        ocw_wbuf_init(&pw, ocd_nl_enc_participant, OCW_MAX_FRAME_SIZE);
        tr.participant = 1;
        ocw_encode_thread_reply(&pw, OCW_PROTOCOL_VERSION, &tr);
        size_t in_len = pw.len;

        uint64_t gen = ++ocd_nl_fan_gen;
        for (size_t idx = 0; idx < r->n_members; idx++)
            for (conn *c = ocd_nl_user_head(r->members[idx]), *next; c; c = next) {
                next = c->u_next;
                if (c->fan_gen == gen) continue;
                c->fan_gen = gen;
                /* No flags means the participation lookup could not
                 * allocate: treat everyone as outside the thread, so the
                 * failure costs a toast rather than inventing one. */
                int in_thread = r->member_participant && r->member_participant[idx];
                if (in_thread) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc_participant, in_len);
                else           ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc,   out_len);
            }
        size_t bklen = r->blocks ? ocd_nl_encode_blocks(r->channel_id, r->message_id, r->blocks) : 0;
        if (bklen) ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, bklen);   /* APPS.md §7 */
        ocd_nl_fanout_actions(ep, conns, r);   /* REQ-058 */
        ocd_nl_fanout_polls(ep, conns, r);     /* REQ-225 */
        ocd_nl_fanout_todos(ep, conns, r);
        ocd_nl_fanout_thread_meta(ep, conns, r);   /* the parent's count and repliers (REQ-060) */
        /* And the notify decision, which a reply never produced at all
         * (REQ-061): the root goes with it, so the emitter can notify the
         * thread's PARTICIPANTS and not merely whoever the channel level
         * would have caught. Fire-and-forget beside the send path's own
         * call, and a no-op when push is unconfigured. */
        if (ocd_nl_demo_ok(OCD_DL_PUSH, 0)) ocd_push_notify(ocd_nl_cur_push(), r->channel_id, r->author_id, r->message_id,
                       r->parent_id);
        /* A reply's URLs unfurl like any other body's (REQ-222). */
        if (!r->ch_e2e) ocd_nl_unfurl_enqueue(r->body, r->body_len, r->channel_id, r->message_id);
    }
    ocd_nl_stt_posted(ep, conns, r);
}

static void result_reply_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    if (ocd_nl_stt_post_failed(ep, conns, c, r)) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice ctx = { r->idem, OCD_IDEM_LEN };
    ocw_error e = { r->err_code, 0, ctx, ocw_slice_str("reply rejected") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

/* A build's release notes (PROTOCOL.md §5.16r): from the cache at once,
 * or fetched from central by the worker and answered when it lands. */
static int frame_release_notes_get(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)dbw; (void)frame; (void)flen; (void)hdr;
    ocw_release_notes_get g;
    ocd_rn_answer a;
    memset(&a, 0, sizeof a);
    if (ocw_decode_release_notes_get(&p, &g) != OCW_OK) {
        uint8_t ebuf[160]; ocw_wbuf ew; ocw_wbuf_init(&ew, ebuf, sizeof ebuf);
        ocw_error err = { OCW_ERR_MALFORMED_FRAME, 0, { NULL, 0 }, ocw_slice_str("not a build id") };
        if (ocw_encode_error(&ew, c->version, &err) == OCW_OK && ocd_nl_out_append(c, ebuf, ew.len) != 0) return -1;
        return FRAME_NEXT;
    }
    ocd_release_notes_worker *rn = ocd_nl_rn_held;   /* this loop's, never another */
    int now = 1;
    if (rn) {
        char id[OCW_BUILD_ID_MAX + 1];
        memcpy(id, g.build_id.ptr, g.build_id.len);
        id[g.build_id.len] = '\0';
        now = ocd_release_notes_ask(rn, id, c->conn_id, &a);
    } else {
        memcpy(a.build_id, g.build_id.ptr, g.build_id.len);
    }
    if (now == 1) {
        size_t len = 0;
        int rc = ocd_nl_rn_frame(&a, &len) == 0 ? ocd_nl_out_append(c, ocd_nl_enc, len) : -1;
        ocd_rn_answer_free(&a);
        if (rc != 0) return -1;
    }
    return FRAME_NEXT;
}
